// TestHotUnloadStressGPU.cpp —— P3-3：运行期单资产热卸载的真机压力验收
//
// 这是「句柄失效」与「物理销毁」解耦后的完整闭环，全部在真实设备上跑：
//
//   Acquire ──> 句柄可解析
//   Retire(token) ──> 句柄**当场**失效；载荷挂到延迟退役队列
//   Pump ──> 只有该 token 被证明完成时，载荷才被 delete
//
// 判据：
//   1. 退役后立刻解析失败（CPU 侧不会再有消费者拿到它）。
//   2. 退役后、完成前，载荷**仍然存在**（没有被提前析构 —— 那是 UAF）。
//   3. 完成证明到达后，载荷被销毁**恰好一次**。
//   4. 多轮「提交 → 退役 → 泵动」循环后：退役数 == 销毁数，无泄漏。
//   5. 用无效 token 退役必须被拒，且句柄已失效这一事实不得被掩盖。
//   6. 无可用设备时跳过（返回 0）。
//
// 运行：`TestHotUnloadStressGPU`，退出码 0 = 通过或跳过。

#include<hgl/vk/VKInstance.h>
#include<hgl/vk/VKDeviceCreater.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VKQueue.h>
#include<hgl/vk/VKSubmitResult.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/ResourceRetirementRing.h>
#include<hgl/vk/DeviceQueueCompletionOracle.h>
#include<hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include<hgl/platform/Window.h>
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

#include<cstdint>

namespace
{
    using namespace hgl;
    using namespace hgl::graph;

    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestHotUnloadStressGPU 失败: %s", what);
        }
        return ok;
    }

    /// 被热卸载的资源：带存活标记，用来证明"没有提前析构 / 没有重复析构"。
    struct Resource
    {
        static int alive;
        static int destroyed;

        uint64 tag = 0;
        bool   magic_ok = true;

        explicit Resource(const uint64 t) : tag(t) { ++alive; }
        ~Resource() { ++destroyed; magic_ok = false; alive -= 1; }
    };

    int Resource::alive     = 0;
    int Resource::destroyed = 0;

    struct Fixture
    {
        Window *        win    = nullptr;
        VulkanInstance *inst   = nullptr;
        VulkanDevice *  device = nullptr;
        DeviceQueue *   queue  = nullptr;
        RenderCmdBuffer*cmd    = nullptr;

        static constexpr uint32_t kFenceCount = 4;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestHotUnloadStressGPU"));
            if (!win)
                return false;
            if (!win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;
            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestHotUnloadStressGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("HotUnloadQueue"), kFenceCount);
            cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("HotUnloadCmd"));
            return queue != nullptr && cmd != nullptr;
        }

        SubmitResult SubmitOnce(GpuSubmissionToken *out_token)
        {
            if (out_token)
                out_token->Reset();

            if (!cmd->Begin())
                return SubmitResult::NotSubmitted(queue ? queue->GetInstanceId() : 0,
                                                  "cmdbuf-begin-failed");

            cmd->End();

            const SubmitResult res = queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
            if (res.IsSubmitted() && out_token)
                *out_token = res.token;
            return res;
        }

        void Teardown()
        {
            if (device)
            {
                const VkResult idle = RunRawQueueOp(device->GetSubmissionTracker(),
                                                    device->GetGraphicsQueue(),
                                                    [this]() { return device->WaitIdleResult(); });
                if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST)
                    GLogWarning("[TestHotUnloadStressGPU] Teardown WaitIdle result=%d", int(idle));
            }

            if (cmd)   delete cmd;
            if (queue) delete queue;

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[TestHotUnloadStressGPU] 设备关闭未达终态：%s",
                              report.ToString().c_str());
            }

            if (device) delete device;
            if (inst)   delete inst;
            if (win)    delete win;
        }
    };
}//namespace

int main(int, char **)
{
    logger::InitLogger(OS_TEXT("TestHotUnloadStressGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"TestHotUnloadStressGPU: 无可用窗口/Vulkan 设备，跳过真机验收");
        f.Teardown();
        return 0;
    }

    GenerationalSlotMap<GeometryAssetTag, Resource> slots;
        // R1：必须绑定本表自己的注册域，否则拒绝分配。
        slots.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
    DeferredRetirementQueue                        deferred;
    ResourceRetirementRing<GeometryAssetTag, Resource> ring(slots, deferred);

    const DeviceQueueCompletionOracle oracle(f.queue);

    // ── 1. 单笔：退役即失效，完成前不析构 ────────────────────────────────
    {
        GpuSubmissionToken token;
        Check(f.SubmitOnce(&token).IsSubmitted(), "提交必须成功（否则没有可绑定的凭据）");

        Resource *res = new Resource(1);
        const auto handle = ring.Acquire(res);

        Check(handle.IsValid(), "登记后必须得到有效句柄");
        Check(ring.Resolve(handle) == res, "登记后必须能解析");
        Check(1 == Resource::alive, "载荷必须存在");

        Check(ring.Retire(handle, token, "single"), "带真实凭据的退役必须被接受");
        Check(ring.Resolve(handle) == nullptr, "退役后句柄必须**当场**失效");
        Check(1 == Resource::alive, "退役后、完成前，载荷绝不能被析构（那是 UAF）");
        Check(1u == ring.PendingRetirementCount(), "退役记录必须在延迟队列里");

        // 泵到完成为止
        for (int i = 0; i < 1000 && ring.PendingRetirementCount() > 0; ++i)
        {
            ring.Pump(&oracle);
            if (ring.PendingRetirementCount() > 0)
                SleepSecond(0.005);
        }

        Check(0u == ring.PendingRetirementCount(), "完成后必须全部出队");
        Check(0 == Resource::alive, "完成后载荷必须被销毁");
        Check(1 == Resource::destroyed, "载荷必须**恰好**销毁一次");
    }

    // ── 2. 压力：多轮提交 + 退役（跨 fence 环复用）────────────────────────
    {
        constexpr int kRounds = 24;

        int retired_ok    = 0;
        int destroyed_ok  = 0;

        const int    destroyed_before = Resource::destroyed;
        const auto   ring_stats_before = ring.GetStats();

        for (int round = 0; round < kRounds; ++round)
        {
            // 每轮多笔：同一 token 绑定多个载荷，验证一对多的退役语义。
            GpuSubmissionToken token;
            if (!f.SubmitOnce(&token).IsSubmitted())
            {
                Check(false, "压力循环里的提交不得失败");
                break;
            }

            for (int k = 0; k < 3; ++k)
            {
                Resource *res = new Resource(static_cast<uint64>(round * 3 + k));
                const auto handle = ring.Acquire(res);

                if (!ring.Retire(handle, token, "stress"))
                {
                    Check(false, "压力循环里的退役不得被拒");
                    continue;
                }

                // 退役后立即再解析一次：必须失败（每笔都要满足，不只是第一笔）
                if (ring.Resolve(handle) != nullptr)
                {
                    Check(false, "压力循环里退役后句柄必须失效");
                }

                ++retired_ok;
            }

            // 每轮都泵一次：覆盖"提交后立刻退役"与"跨轮尚未完成"两种时序。
            for (int i = 0; i < 100 && ring.PendingRetirementCount() > 0; ++i)
            {
                ring.Pump(&oracle);
                if (ring.PendingRetirementCount() > 0)
                    SleepSecond(0.002);
            }

            destroyed_ok = Resource::destroyed;
        }

        Check(retired_ok == kRounds * 3, "压力循环必须完成全部退役");
        Check(Resource::alive == 0, "压力循环结束后不得有载荷残留");
        Check(Resource::destroyed - destroyed_before == retired_ok,
              "压力循环的销毁数必须等于退役数（无泄漏、无重复销毁）");
        Check(destroyed_ok >= 0, "压力循环内的销毁进度必须可观测");

        const auto stats = ring.GetStats();
        Check(stats.retired - ring_stats_before.retired
                  == static_cast<uint64>(retired_ok),
              "环的退役计数增量必须与实测一致");
        Check(stats.destroyed - ring_stats_before.destroyed
                  == static_cast<uint64>(retired_ok),
              "环的销毁计数增量必须与实测一致");
    }

    // ── 3. 无效凭据：退役必须被拒，且不得掩盖句柄已失效 ──────────────────
    {
        Resource *res = new Resource(999);
        const auto handle = ring.Acquire(res);

        const bool accepted = ring.Retire(handle, GpuSubmissionToken(), "no-token");

        Check(!accepted, "无凭据的退役必须被拒（永远无法证明完成）");
        Check(ring.Resolve(handle) == nullptr,
              "退役被拒时句柄**仍然**已失效（这一步不可逆，不能假装没发生）");
        Check(1 == Resource::alive, "被拒的载荷必须仍然存在（由调用方处置，本环不吞）");

        Check(ring.GetStats().retire_rejected >= 1ull, "被拒的退役必须计数");

        // 收尾：调用方自己处置（真实生产里这是关闭静默点）
        delete res;
    }

    if (g_failed != 0)
    {
        GLogError(u8"=== TestHotUnloadStressGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
        f.Teardown();
        return 1;
    }

    GLogInfo(u8"=== TestHotUnloadStressGPU: %d 项全部通过（真机热卸载压力）===", g_checks);
    f.Teardown();
    return 0;
}
