/**
 * TestNativeSyncObjectRetireGPU.cpp —— c17-native-sync-objects：原生同步对象的身份与退役前置
 *
 * 被验收对象：`::hgl::render::vulkan::SyncObjectLedger`（`inc/hgl/render/vulkan/SyncObjectLedger.h`）。
 *
 * 为什么需要它：`Fence`/`Semaphore` 原本只有 `TrackObject`/`UntrackObject`（泄漏可见性），
 * 没有身份、没有「现在能不能销毁」的判据。于是「在飞提交仍引用时销毁」只能靠调用方
 * 记得先等——忘了就是 UAF，而泄漏计数器什么也看不见。
 *
 * 断言：
 *   NS-1 身份幂等：同一对象重复登记返回同一身份；空对象不发放身份。
 *   NS-2 未 signal 的 fence ⇒ `InFlight`，受理必须拒绝且**零状态变化**
 *        （身份仍可解析、存活数不变、载荷不被交出）。
 *   NS-3 已 signal 的 fence ⇒ `Ready` ⇒ 受理并恰好交出一次载荷，身份立即失效。
 *   NS-4 指针复用：释放后新建的 fence 即使拿到同一地址，**旧身份**仍必须解析失败
 *        （代际保护——这是裸指针永远做不到的部分）。
 *   NS-5 二进制 semaphore 没有可查询计数 ⇒ 未担保必须判 `Unproven`（不是 InFlight，
 *        等待不会自动变好）；调用方担保后才放行。
 *   NS-6 timeline semaphore 用驱动计数判定：达到声明值才 `Ready`，未达到是 `InFlight`。
 *   NS-7 关闭报告：仍有未收敛条目 ⇒ `ok=false` 且计数准确；关闭后全部身份失效。
 *
 * 诚实边界：本用例验证的是**簿的口径**，不覆盖五个持有者的迁移
 * （`Queue`/`GpuUploadQueue`/`SwapchainModule`/`VKSwapchainRenderTarget`/
 * `RenderTargetManager`）。未迁移的持有者保持接线前行为（自行 delete），
 * 逐持有者接入归 `c20-staging-io` / `c33-render-target`。
 */

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKFence.h>
#include <hgl/render/vulkan/VKSemaphore.h>
#include <hgl/render/vulkan/SyncObjectLedger.h>
#include <hgl/platform/Window.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/Smart.h>
#include <hgl/type/String.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }

    using FenceHandle     = SyncFenceHandle;
    using SemaphoreHandle = SyncSemaphoreHandle;

    void RunSyncObjectLedger(Device *device)
    {
        SyncObjectLedger ledger;

        // ── NS-1：身份幂等 ────────────────────────────────────────────────
        AutoDelete<Fence> signaled(device->CreateFence(
            ObjectNameBuilder(AnsiString("SyncLedgerSignaled")), true));
        if (!Check(signaled != nullptr, "NS-1 前置：已 signal 的 fence 必须创建成功"))
            return;

        const FenceHandle signaled_handle = ledger.AcquireFence(signaled);
        Check(signaled_handle.IsValid(), "NS-1 必须为 fence 发放身份");
        Check(ledger.AcquireFence(signaled) == signaled_handle,
              "NS-1 同一对象重复登记必须返回同一身份（幂等）");
        Check(!ledger.AcquireFence(nullptr).IsValid(), "NS-1 空对象不得发放身份");
        Check(ledger.LiveFenceCount() == 1u, "NS-1 幂等登记不得增加存活数");

        // ── NS-2：未 signal ⇒ InFlight，拒绝且零状态变化 ──────────────────
        AutoDelete<Fence> pending(device->CreateFence(
            ObjectNameBuilder(AnsiString("SyncLedgerPending")), false));
        if (!Check(pending != nullptr, "NS-2 前置：未 signal 的 fence 必须创建成功"))
            return;

        const FenceHandle pending_handle = ledger.AcquireFence(pending);
        if (!Check(pending_handle.IsValid(), "NS-2 前置：必须发放身份"))
            return;

        Check(ledger.QueryFence(pending_handle) == SyncRetireVerdict::InFlight,
              "NS-2 未 signal 的 fence 必须判 InFlight");

        const uint32 live_before = ledger.LiveFenceCount();
        const uint64 retired_before = ledger.GetStats().retired_fences;

        Fence *handed = nullptr;
        Check(!ledger.RetireFence(pending_handle, handed),
              "NS-2 未 signal 的 fence 受理必须被拒绝");
        Check(handed == nullptr, "NS-2 拒绝不得交出载荷");
        Check(ledger.LiveFenceCount() == live_before, "NS-2 拒绝不得改变存活数");
        Check(ledger.GetStats().retired_fences == retired_before, "NS-2 拒绝不得计入已退休");
        Check(ledger.GetStats().rejected_in_flight >= 1u, "NS-2 拒绝必须计入 in_flight 计数");
        Check(ledger.QueryFence(pending_handle) == SyncRetireVerdict::InFlight,
              "NS-2 拒绝后身份必须仍然有效（仍可查询）");

        // ── NS-3：已 signal ⇒ Ready，受理并恰好交出一份 ──────────────────
        Check(ledger.QueryFence(signaled_handle) == SyncRetireVerdict::Ready,
              "NS-3 已 signal 的 fence 必须判 Ready");

        // 所有权先交出去，避免 AutoDelete 与退役路径各删一次。
        Fence *const signaled_ptr = signaled;
        signaled.Discard();

        Fence *released = nullptr;
        if (!Check(ledger.RetireFence(signaled_handle, released) && released == signaled_ptr,
                   "NS-3 受理必须恰好交出原载荷"))
        {
            delete released;
            return;
        }

        Check(signaled_handle.IsValid(),
              "NS-3 句柄是值类型，受理不改变其字节（失效体现为解析 Stale）");
        Check(ledger.QueryFence(signaled_handle) == SyncRetireVerdict::Stale,
              "NS-3 受理后旧身份必须失效");
        Check(ledger.LiveFenceCount() == 1u, "NS-3 受理后只应剩下未 signal 的那一个");

        // 载荷所有权已交回：由本用例删除，簿不再持有。
        delete released;

        // ── NS-4：指针复用不得让旧身份复活 ────────────────────────────────
        AutoDelete<Fence> reused(device->CreateFence(
            ObjectNameBuilder(AnsiString("SyncLedgerReused")), true));
        if (!Check(reused != nullptr, "NS-4 前置：新 fence 必须创建成功"))
            return;

        const FenceHandle reused_handle = ledger.AcquireFence(reused);
        Check(reused_handle.IsValid() && reused_handle != signaled_handle,
              "NS-4 新对象必须得到新身份（即使地址相同，代际也不相同）");
        Check(ledger.QueryFence(signaled_handle) == SyncRetireVerdict::Stale,
              "NS-4 旧身份不得因为地址被复用而复活");

        Fence *reused_payload = nullptr;
        Check(!ledger.RetireFence(signaled_handle, reused_payload),
              "NS-4 用旧身份受理退役必须被拒绝");
        Check(reused_payload == nullptr, "NS-4 旧身份拒绝不得交出新对象");

        // ── NS-5：二进制 semaphore 必须要求外部完成证明 ───────────────────
        AutoDelete<Semaphore> binary(device->CreateGPUSemaphore(
            ObjectNameBuilder(AnsiString("SyncLedgerBinary"))));
        if (!Check(binary != nullptr, "NS-5 前置：二进制 semaphore 必须创建成功"))
            return;

        const SemaphoreHandle binary_handle = ledger.AcquireSemaphore(binary);
        if (!Check(binary_handle.IsValid(), "NS-5 前置：必须发放身份"))
            return;

        Check(ledger.QuerySemaphore(binary_handle) == SyncRetireVerdict::Unproven,
              "NS-5 二进制 semaphore 无查询接口 ⇒ 未担保必须判 Unproven");

        Semaphore *binary_out = nullptr;
        Check(!ledger.RetireSemaphore(binary_handle, binary_out),
              "NS-5 未担保的二进制 semaphore 受理必须被拒绝");
        Check(binary_out == nullptr, "NS-5 拒绝不得交出载荷");
        Check(ledger.GetStats().rejected_unproven >= 1u,
              "NS-5 拒绝必须计入 unproven（与 in_flight 区分）");

        Semaphore *const binary_ptr = binary;
        binary.Discard();

        Check(ledger.RetireSemaphore(binary_handle, binary_out, 0, true) && binary_out == binary_ptr,
              "NS-5 调用方担保完成后必须受理");
        delete binary_out;

        // ── NS-6：timeline semaphore 用驱动计数判定 ───────────────────────
        AutoDelete<Semaphore> timeline(device->CreateTimelineSemaphore(
            ObjectNameBuilder(AnsiString("SyncLedgerTimeline")), 5));
        if (!Check(timeline != nullptr, "NS-6 前置：timeline semaphore 必须创建成功"))
            return;

        const SemaphoreHandle timeline_handle = ledger.AcquireSemaphore(timeline);
        if (!Check(timeline_handle.IsValid(), "NS-6 前置：必须发放身份"))
            return;

        // R1-b：计数只说明「信号已发生」，不说明「等待它的提交已结束」。
        // 没有等待者收敛担保时，即使计数到达也不得判 Ready。
        Check(ledger.QuerySemaphore(timeline_handle, 5) == SyncRetireVerdict::Unproven,
              "NS-6 仅计数到达、无等待者担保时必须判 Unproven（不得判 Ready）");
        Check(ledger.QuerySemaphore(timeline_handle, 5, false, true) == SyncRetireVerdict::Ready,
              "NS-6 计数达到声明值且等待者已收敛必须判 Ready");
        Check(ledger.QuerySemaphore(timeline_handle, 6, false, true) == SyncRetireVerdict::InFlight,
              "NS-6 计数未达到声明值必须判 InFlight");

        Semaphore *timeline_out = nullptr;
        Check(!ledger.RetireSemaphore(timeline_handle, timeline_out, 5),
              "NS-6 仅有计数、无等待者担保的受理必须被拒绝");
        Check(timeline_out == nullptr, "NS-6 拒绝不得交出载荷");
        Check(!ledger.RetireSemaphore(timeline_handle, timeline_out, 6, false, true),
              "NS-6 等待者已收敛但计数未达到声明值的受理必须被拒绝");

        Semaphore *const timeline_ptr = timeline;
        timeline.Discard();

        Check(ledger.RetireSemaphore(timeline_handle, timeline_out, 5, false, true)
              && timeline_out == timeline_ptr,
              "NS-6 计数达到声明值且等待者已收敛后受理必须成功");
        delete timeline_out;

        // ── NS-7：关闭报告 ────────────────────────────────────────────────
        const SyncObjectLedger::CloseReport report = ledger.Close();

        Check(!report.ok, "NS-7 仍有未收敛条目时关闭报告必须为失败");
        Check(report.fences_left == 2u, "NS-7 未收敛 fence 计数必须准确（pending + reused）");
        Check(report.semaphores_left == 0u, "NS-7 未收敛 semaphore 计数必须准确");
        Check(ledger.LiveFenceCount() == 0u, "NS-7 关闭后存活计数必须归零");
        Check(ledger.QueryFence(pending_handle) == SyncRetireVerdict::Stale,
              "NS-7 关闭后全部身份必须失效");

        // 载荷仍归本用例：簿在关闭时**不得**替调用方删除。
        Check(pending != nullptr && reused != nullptr,
              "NS-7 关闭不得销毁仍归调用方的载荷");
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestNativeSyncObjectRetireGPU"));

    InitNativeWindowSystem();
    Window *win = CreateRenderWindow(OS_TEXT("TestNativeSyncObjectRetireGPU"));
    if (!win || !win->Create(64, 64))
    {
        GLogWarning(u8"无可用窗口，跳过原生同步对象真机验收");
        if (win)
            delete win;
        return 77;
    }

    CreateInstanceLayerInfo cili{};
    cili.lunarg.standard_validation = true;
    cili.khronos.validation         = true;

    InitVulkanInstanceProperties();
    auto *validation = new vk_validation_test::ValidationCountOut;
    Instance *inst = CreateInstance(U8_TEXT("TestNativeSyncObjectRetireGPU"), validation, &cili);

    if (!inst)
    {
        GLogWarning(u8"无可用 Vulkan 实例，跳过原生同步对象真机验收");
        delete validation;
        delete win;
        return 77;
    }

    Device *device = CreateRenderDevice(inst, win, nullptr);

    if (!device)
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过原生同步对象真机验收");
        delete inst;
        delete validation;
        delete win;
        return 77;
    }

    RunSyncObjectLedger(device);

    const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
    Check(report.IsTerminalSuccess(), "设备关闭必须终态成功");
    delete device;

    const uint32_t validation_errors = validation ? validation->TotalErrors() : 0u;
    delete inst;
    delete win;

    Check(validation_errors == 0u, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestNativeSyncObjectRetireGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestNativeSyncObjectRetireGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
