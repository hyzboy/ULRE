// TestDeferredRetirementGPU.cpp —— P3-2：延迟退役在**真实设备**上的多帧/环复用验收
//
// 与 `TestDeferredRetirementQueue`（纯 CPU 三态纪律）互补：
//   - 纯 CPU 用例证明「实现里写的是这套语义」；
//   - 本用例证明「运行时真的是这套语义」—— token 由真实 vkQueueSubmit2 产生，
//     `DeviceQueueCompletionOracle` 走真实结构化 `QueryToken()` 判定，
//     记录被回收后再由结构校验 + 已证明水位兜底，
//     fence 环复用后早先的退役记录仍能被正确释放。
//
// 判据：
//   1. 每次成功提交都拿到有效 token，且能入队。
//   2. 释放**只发生在该条自己的提交被证明完成之后**（逐条比对水位）。
//   3. 提交次数 > fence_count（槽位复用）后，全部记录仍各释放**恰好一次** ——
//      这是环复用下延迟退役的核心判据。
//   4. 伪造 token（队列身份不符）⇒ 判定 Unknown ⇒ 永不被释放、且队列不丢记录。
//   5. 无可用设备/窗口时记录日志并跳过（返回 0），与 TestSubmissionEvidenceGPU 同口径。
//
// 运行：`TestDeferredRetirementGPU`，退出码 0 = 通过或跳过。

#include<hgl/vk/VKInstance.h>
#include<hgl/vk/VKDeviceCreater.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VKQueue.h>
#include<hgl/vk/VKSubmitResult.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/DeferredRetirementQueue.h>
#include<hgl/vk/DeviceQueueCompletionOracle.h>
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
            GLogError(u8"TestDeferredRetirementGPU 失败: %s", what);
        }
        return ok;
    }

    /// 每条退役记录的观测点：释放时刻看到的「已证明水位」。
    struct Observed
    {
        void *             payload    = nullptr;
        GpuSubmissionToken token;
        uint64_t           serial     = 0;
        bool               released   = false;

        /// 泵动**之前**该条是否已被证明完成（已证明水位或单次完成证明，任一成立）。
        /// 释放回调只在这个标记为真时才会被调用 —— 这就是「不得提前释放」的判据。
        bool               verified_before_pump = false;
        bool               verified_at_release  = false;
        int                release_times        = 0;
    };

    constexpr int kMaxObserved = 32;

    Observed g_observed[kMaxObserved];
    int      g_observed_count = 0;

    void ObserveRelease(void * /*owner*/, void *payload)
    {
        for (int i = 0; i < g_observed_count; ++i)
        {
            if (g_observed[i].payload != payload)
                continue;

            g_observed[i].released = true;
            g_observed[i].verified_at_release = g_observed[i].verified_before_pump;
            ++g_observed[i].release_times;
            return;
        }
    }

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
            win = CreateRenderWindow(OS_TEXT("TestDeferredRetirementGPU"));
            if (!win)
                return false;
            if (!win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;
            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestDeferredRetirementGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("RetireTestQueue"), kFenceCount);
            cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("RetireTestCmd"));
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

        /// 一次泵动：先记录当前每条记录是否已被证明完成，再让队列按判定器决定。
        int Pump(DeferredRetirementQueue &retirement, const DeviceQueueCompletionOracle &oracle)
        {
            const uint64_t proven = queue->GetProvenCompletedSerial();

            for (int i = 0; i < g_observed_count; ++i)
            {
                Observed &obs = g_observed[i];
                if (obs.released)
                    continue;

                // 与判定器同一口径：已证明水位 或 单次完成证明，任一成立即视为已证明完成。
                obs.verified_before_pump =
                    (proven != 0 && obs.serial <= proven)
                    || queue->IsSubmissionComplete(obs.token);
            }

            return retirement.Pump(&oracle);
        }

        void Teardown()
        {
            if (device)
            {
                const VkResult idle = RunRawQueueOp(device->GetSubmissionTracker(),
                                                    device->GetGraphicsQueue(),
                                                    [this]() { return device->WaitIdleResult(); });
                if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST)
                    GLogWarning("[TestDeferredRetirementGPU] Teardown WaitIdle result=%d", int(idle));
            }

            if (cmd)   delete cmd;
            if (queue) delete queue;

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[TestDeferredRetirementGPU] 设备关闭未达终态：%s",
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
    logger::InitLogger(OS_TEXT("TestDeferredRetirementGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"TestDeferredRetirementGPU: 无可用窗口/Vulkan 设备，跳过真机验收");
        f.Teardown();
        return 0;
    }

    DeferredRetirementQueue      retirement;
    const DeviceQueueCompletionOracle oracle(f.queue);

    // 静态存储的"资源"：本用例只关心释放时机，不涉及真实 GPU 资源。
    static uint64_t payload_storage[Fixture::kFenceCount + 4];

    // ── 1. 提交 > fence_count 次（触发槽位复用），逐条入队 ──
    const int submit_total = static_cast<int>(Fixture::kFenceCount) + 4;
    int enqueued = 0;

    for (int i = 0; i < submit_total; ++i)
    {
        GpuSubmissionToken token;
        const SubmitResult res = f.SubmitOnce(&token);

        Check(res.IsSubmitted(), "每次提交都必须成功（否则环复用判据失去前提）");
        Check(token.IsValid(), "成功提交必须交出有效 token");

        Observed &obs = g_observed[g_observed_count];
        obs.payload = &payload_storage[i];
        obs.token   = token;
        obs.serial  = token.submit_serial;
        ++g_observed_count;

        if (retirement.Enqueue(&payload_storage[i], nullptr, ObserveRelease, token, "gpu-retire"))
            ++enqueued;
    }

    Check(enqueued == submit_total, "全部提交都必须成功入队（token 有效即应被接受）");
    Check(retirement.PendingCount() == static_cast<uint32>(submit_total),
          "刚入队时全部记录必须仍在队列里（尚未证明完成）");

    // ── 2. 泵动直到全部释放（有限轮询，避免无限等待） ──
    for (int i = 0; i < 1000 && retirement.PendingCount() > 0; ++i)
    {
        f.Pump(retirement, oracle);
        if (retirement.PendingCount() > 0)
            SleepSecond(0.005);
    }

    Check(retirement.PendingCount() == 0, "水位追平后全部记录必须被释放");

    // ── 3. 每条记录：释放过一次，且释放时它自己的提交已被证明完成 ──
    int released_total = 0;

    for (int i = 0; i < g_observed_count; ++i)
    {
        const Observed &obs = g_observed[i];

        Check(obs.released, "每条记录都必须被释放");
        Check(1 == obs.release_times, "每条记录必须**恰好**释放一次（不得重复）");
        Check(obs.verified_at_release,
              "释放只能发生在该条自己的提交被证明完成之后（不得提前释放）");
        ++released_total;
    }

    Check(released_total == submit_total, "释放总数必须等于入队总数");

    const auto stats = retirement.GetStats();
    Check(0ull == stats.rejected_no_token, "真实 token 入队不得被拒");
    Check(static_cast<uint64>(submit_total) == stats.total_released, "释放计数必须与提交数一致");

    // ── 4. 伪造 token ⇒ Unknown ⇒ 永不释放且记录保留 ──
    {
        GpuSubmissionToken forged;
        forged.queue_instance    = f.queue->GetInstanceId() + 1u;   // 不是本队列的证据
        forged.device_generation = f.queue->GetDeviceGeneration();
        forged.submit_serial     = 1;
        forged.fence_index       = 0;
        forged.submitted         = 1;

        static uint64_t foreign_payload = 0;

        Check(retirement.Enqueue(&foreign_payload, nullptr, ObserveRelease, forged, "foreign"),
              "伪造 token 结构上有效，因此允许入队（由判定器决定是否可释放）");

        for (int i = 0; i < 8; ++i)
            f.Pump(retirement, oracle);

        Check(1u == retirement.PendingCount(), "身份不符的 token 必须一直保留（Unknown，不得当成完成）");
        Check(retirement.GetStats().unknown_kept >= 8ull, "每次 Unknown 都必须计数");

        // 收尾：关闭点交接（不回调），确认可诊断区域完整
        ValueArray<DeferredRetirementQueue::Record> left;
        retirement.Drain(left);
        Check(1 == left.GetCount(), "关闭点必须能交出剩余记录用于对账");
        Check(0u == retirement.PendingCount(), "Drain 后队列必须为空");
    }

    if (g_failed != 0)
    {
        GLogError(u8"=== TestDeferredRetirementGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
        f.Teardown();
        return 1;
    }

    GLogInfo(u8"=== TestDeferredRetirementGPU: %d 项全部通过（真机多帧 + fence 环复用）===", g_checks);
    f.Teardown();
    return 0;
}
