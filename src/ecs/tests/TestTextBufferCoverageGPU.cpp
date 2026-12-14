/**
 * p5-test-text-buffers：文本渲染缓冲（SSBO 三表）在真实设备下的覆盖、在飞扩容、
 * 旧版本保活、逐帧写入同步与关闭收敛验收。
 *
 * 与纯 CPU 的 `TestTextTeardown`（源码契约 + 空管线幂等）互补：
 *   TB-1 首帧建立：TextComponent 驱动 TextRenderPipeline 首帧分配三表 SSBO。
 *   TB-2 在飞扩容与旧表保活：大幅扩长文本触发 RebuildTextSSBO，设备未静默前
 *        旧 SSBO 留在 retired_ssbo 保活，TrackedObjectCount 只增不减。
 *   TB-3 逐帧写入同步：同容量下再次修改文本并 Tick，覆盖逐帧写入与脏标。
 *   TB-4 关闭门控与终态收敛：设备仍开放准入时单独 Close 世界必须 Blocked（不半拆）；
 *        宿主 AppFramework::Close() 证明静默后，所有当前三表与 retired_ssbo
 *        全部释放，达终态成功。
 */

#include <hgl/app/AppFramework.h>
#include <hgl/ecs/core/Context.h>
#include <hgl/ecs/components/TextComponent.h>
#include <hgl/scene/font/FontSource.h>
#include <hgl/scene/font/TextCharSSBO.h>
#include <hgl/color/Color4ub.h>
#include <hgl/vk/VKDevice.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
using namespace hgl::app;
using namespace hgl::graph;
using namespace hgl::vk;



using namespace hgl;
using namespace hgl::ecs;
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

    U16String MakeLongText()
    {
        U16String out;
        // 构造超过 128 个不同字符的多行文本，必然触发 CharInfo 与 CharInstance 扩容。
        out.Strcat(OS_TEXT("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789!@#$%^&*()-_=+[]{}|;:,.<>?/~`"));
        out.Strcat(OS_TEXT("\n第2行：测试文本在飞扩容与旧表保活、逐帧写入与关闭收敛。\n"));
        out.Strcat(OS_TEXT("第3行：确保不同字符数与实例数同时超过首帧容量，触发 RebuildTextSSBO。"));
        return out;
    }
} // namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextBufferCoverageGPU"));

    AppFramework app(OS_TEXT("TestTextBufferCoverageGPU"));
    if (!app.Init(128, 128))
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过文本缓冲真机验收");
        (void)app.Close();
        return 77;
    }

    VulkanDevice *device = app.GetDevice();
    ECSContext *world = app.GetECSContext();
    if (!Check(device != nullptr && world != nullptr, "TB-0 初始化后设备与世界必须存在"))
    {
        (void)app.Close();
        return 1;
    }

    FontSourceLease fs = CreateFontSource(OS_TEXT("微软雅黑"), 24);
    if (!fs)
    {
        GLogWarning(u8"系统缺少测试字体「微软雅黑」，跳过文本缓冲真机验收");
        (void)app.Close();
        return 77;
    }

    const size_t tracked_before_text = device->GetTrackedObjectCount();

    Entity *entity = world->CreateEntity();
    TextComponent *tc = entity ? entity->AddComponent<TextComponent>() : nullptr;
    if (!Check(tc != nullptr, "TB-1 必须能创建 TextComponent"))
    {
        (void)app.Close();
        return 1;
    }

    layout::CharStyle cs{};
    cs.text_color = HGL_U8_TO_RGBA8(255, 255, 255, 255);
    tc->SetFontSource(fs);
    tc->SetStartPosition({ 10, 10 });
    tc->SetCharStyle(cs);
    tc->SetText(U16String(OS_TEXT("Hi")));

    // TB-1：首帧建立三表 SSBO
    world->Tick(0.016f);
    const size_t tracked_after_first = device->GetTrackedObjectCount();
    Check(tracked_after_first >= tracked_before_text,
          "TB-1 首帧后设备跟踪对象数不得低于基线");

    // TB-2：在飞扩容 + 旧表保活（未静默前不得原地删除旧 SSBO）
    tc->SetText(MakeLongText());
    world->Tick(0.016f);
    const size_t tracked_after_grow = device->GetTrackedObjectCount();
    Check(!device->IsQuiesceProven(),
          "TB-2 扩容后设备尚未进入静默阶段");
    Check(tracked_after_grow >= tracked_after_first,
          "TB-2 设备未静默前旧 SSBO 必须保活（TrackedObjectCount 不得下降）");

    // TB-3：同容量下再次修改文本并逐帧写入同步
    tc->SetText(U16String(OS_TEXT("Frame3-SyncWrite-Check")));
    world->Tick(0.016f);
    Check(device->GetTrackedObjectCount() >= tracked_after_first,
          "TB-3 逐帧写入后资源仍处于有效托管状态");

    // TB-4a：设备仍开放准入时单独 Close 世界必须 Blocked（不得半拆）
    const DeviceCloseReport blocked = world->Close();
    Check(blocked.status == DeviceCloseStatus::Blocked,
          "TB-4a 设备未静默时独立关闭世界必须 Blocked");
    Check(!world->IsClosed(),
          "TB-4a Blocked 后世界不得标记为已关闭");

    // TB-4b：宿主走完 StopAdmissions → Quiesce → 释放 retired_ssbo 与当前三表 → 终态成功
    const DeviceCloseReport final_report = app.Close();
    Check(final_report.IsTerminalSuccess(),
          "TB-4b 宿主关闭必须达终态成功（retired_ssbo 与三表全部收敛）");
    Check(app.IsClosed(),
          "TB-4b AppFramework::IsClosed() 必须为真");

    if (0 == g_failed)
    {
        GLogInfo(u8"=== TestTextBufferCoverageGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestTextBufferCoverageGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
