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
//   6. R3 `rh3-multi-queue`：graphics/compute/upload 四条 wrapper（含同物理队列的两个
//      wrapper）各提交一次 ⇒ 序号都是 1；共用一个退役队列时，`MultiQueueCompletionOracle`
//      按真实身份路由，完成一条只释放一条，其余在飞记录不得被跨队列背书。
//   7. 0 Validation Error：全程验证层错误计数必须为 0（注入计数器断言，不靠人眼看日志）。
//
// 运行：`TestDeferredRetirementGPU`，退出码 0 = 通过或跳过。

#include<hgl/render/vulkan/Instance.h>
#include<hgl/render/vulkan/DeviceCreator.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKSubmitResult.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/DeferredRetirementQueue.h>
#include<hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include<hgl/platform/Window.h>

#include"TestVKValidationCount.h"
#include<hgl/time/Time.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

#include<cstdint>
using namespace hgl::render;
using namespace hgl::render::vulkan;



namespace
{
    using namespace hgl;
    using namespace hgl::scene;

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

    /// 该条记录此刻是否已有**它自己队列**的完成证明（与判定器同一口径：
    /// 已证明水位 或 单次完成证明，任一成立）。绝不跨队列比序号。
    bool ProvenOn(Queue *queue, const GpuSubmissionToken &token, const uint64_t serial)
    {
        if (queue == nullptr)
            return false;

        const uint64_t proven = queue->GetProvenCompletedSerial();
        return (proven != 0 && serial <= proven) || queue->IsSubmissionComplete(token);
    }

    /// 每条退役记录的观测点：释放时刻看到的「已证明水位」。
    struct Observed
    {
        void *             payload    = nullptr;
        GpuSubmissionToken token;
        Queue *      queue      = nullptr;
        uint64_t           serial     = 0;
        bool               released   = false;

        /// 泵动**之前**该条是否已被证明完成（已证明水位或单次完成证明，任一成立）。
        /// 释放回调要求「泵动前已证明」或「释放这一刻已证明」任一成立 —— 这就是
        /// 「不得提前释放」的判据。两者取或而非只取前者：快照与泵动之间 fence 可能
        /// 刚好信号（空提交在真机上微秒级完成），只取前者会把合法释放误判为失败。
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
            g_observed[i].verified_at_release =
                g_observed[i].verified_before_pump
                || ProvenOn(g_observed[i].queue, g_observed[i].token, g_observed[i].serial);
            ++g_observed[i].release_times;
            return;
        }
    }

    /// R3 `rh3-multi-queue`：多队列观测点。每条记录绑定**它自己的** wrapper，
    /// 证明完成时只查那条队列的水位/单次证明，绝不跨队列比序号。
    struct MqObserved
    {
        void *             payload    = nullptr;
        GpuSubmissionToken token;
        Queue *      queue      = nullptr;
        uint64_t           serial     = 0;
        bool               released   = false;
        bool               verified_before_pump = false;
        bool               verified_at_release  = false;
        int                release_times        = 0;
    };

    constexpr int kMaxMqObserved = 8;

    MqObserved g_mq_observed[kMaxMqObserved];
    int        g_mq_count = 0;

    void ObserveMqRelease(void * /*owner*/, void *payload)
    {
        for (int i = 0; i < g_mq_count; ++i)
        {
            if (g_mq_observed[i].payload != payload)
                continue;

            g_mq_observed[i].released = true;
            g_mq_observed[i].verified_at_release =
                g_mq_observed[i].verified_before_pump
                || ProvenOn(g_mq_observed[i].queue, g_mq_observed[i].token, g_mq_observed[i].serial);
            ++g_mq_observed[i].release_times;
            return;
        }
    }

    void MqMarkProven()
    {
        for (int i = 0; i < g_mq_count; ++i)
        {
            MqObserved &obs = g_mq_observed[i];
            if (obs.released || obs.queue == nullptr)
                continue;

            obs.verified_before_pump = ProvenOn(obs.queue, obs.token, obs.serial);
        }
    }

    struct Fixture
    {
        Window *        win    = nullptr;
        Instance *inst   = nullptr;
        Device *  device = nullptr;
        Queue *   queue  = nullptr;

        static constexpr uint32_t kFenceCount  = 4;
        static constexpr int      kSubmitTotal = static_cast<int>(kFenceCount) + 4;

        // 每次提交一个命令缓冲：同一 CB 不等完成就连续提交会处于 pending 态，
        // 违反 VUID-vkBeginCommandBuffer-00049 / VUID-vkQueueSubmit2-commandBuffer-03875。
        // fence 环复用判据不受影响 —— 复用的是队列的 fence 槽，不是命令缓冲。
        RenderCmdBuffer *cmds[kSubmitTotal] = {};

        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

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

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestDeferredRetirementGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;   // CreateInstance 失败时不接管所有权
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("RetireTestQueue"), kFenceCount);
            if (!queue)
                return false;

            for (int i = 0; i < kSubmitTotal; ++i)
            {
                cmds[i] = device->CreateRenderCommandBuffer(ObjectNameBuilder("RetireTestCmd"));
                if (!cmds[i])
                    return false;
            }
            return true;
        }

        SubmitResult SubmitOnce(int index, GpuSubmissionToken *out_token)
        {
            if (out_token)
                out_token->Reset();

            RenderCmdBuffer *cmd = cmds[index];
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
            for (int i = 0; i < g_observed_count; ++i)
            {
                Observed &obs = g_observed[i];
                if (obs.released)
                    continue;

                obs.verified_before_pump = ProvenOn(queue, obs.token, obs.serial);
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

            for (int i = 0; i < kSubmitTotal; ++i)
            {
                if (cmds[i]) { delete cmds[i]; cmds[i] = nullptr; }
            }
            if (queue) delete queue;

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[TestDeferredRetirementGPU] 设备关闭未达终态：%s",
                              report.ToString().c_str());
            }

            if (device) delete device;

            // validation 归实例所有，销毁实例前取快照（含关闭路径的错误）。
            if (validation) validation_errors = validation->TotalErrors();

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
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    DeferredRetirementQueue      retirement;
    const DeviceQueueCompletionOracle oracle(f.queue);

    // 静态存储的"资源"：本用例只关心释放时机，不涉及真实 GPU 资源。
    static uint64_t payload_storage[Fixture::kSubmitTotal];

    // ── 1. 提交 > fence_count 次（触发槽位复用），逐条入队 ──
    const int submit_total = Fixture::kSubmitTotal;
    int enqueued = 0;

    for (int i = 0; i < submit_total; ++i)
    {
        GpuSubmissionToken token;
        const SubmitResult res = f.SubmitOnce(i, &token);

        Check(res.IsSubmitted(), "每次提交都必须成功（否则环复用判据失去前提）");
        Check(token.IsValid(), "成功提交必须交出有效 token");

        Observed &obs = g_observed[g_observed_count];
        obs.payload = &payload_storage[i];
        obs.token   = token;
        obs.queue   = f.queue;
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

    // ── 5. R3 rh3-multi-queue：多物理队列 / 同物理队列多 wrapper 共享一个退役队列 ──
    //
    // 四条 wrapper 各提交一次空 CB ⇒ 四条环的 submit_serial 都是 1。
    // 这正是「跨队列比序号」会出错的构造：先完成的那条不得替其余三条背书。
    {
        constexpr uint32_t kMqFenceCount = 2;
        constexpr int      kMqQueues     = 4;

        Queue *    mq_queue[kMqQueues] = {};
        CommandBuffer *mq_cmd[kMqQueues]   = {};

        // g0/g1/compute 都来自 graphics 族（g0 与 g1 共用同一个 VkQueue）；
        // upload 来自 transfer 族（无专用 transfer 族时回落到 graphics 队列）。
        mq_queue[0] = f.device->CreateQueue(ObjectNameBuilder("MqGraphics0"), kMqFenceCount);
        mq_queue[1] = f.device->CreateQueue(ObjectNameBuilder("MqGraphics1"), kMqFenceCount);
        mq_queue[2] = f.device->CreateQueue(ObjectNameBuilder("MqCompute"),   kMqFenceCount);
        mq_queue[3] = f.device->CreateTransferQueue(ObjectNameBuilder("MqUpload"), kMqFenceCount);

        mq_cmd[0] = f.device->CreateRenderCommandBuffer(ObjectNameBuilder("MqCmdG0"));
        mq_cmd[1] = f.device->CreateRenderCommandBuffer(ObjectNameBuilder("MqCmdG1"));
        mq_cmd[2] = f.device->CreateComputeCommandBuffer(ObjectNameBuilder("MqCmdC"));
        mq_cmd[3] = f.device->CreateTransferTextureCommandBuffer(ObjectNameBuilder("MqCmdU"));

        bool created = true;
        for (int i = 0; i < kMqQueues; ++i)
            created = created && mq_queue[i] != nullptr && mq_cmd[i] != nullptr;

        if (!Check(created, "四条 wrapper 与四个命令缓冲都必须创建成功"))
        {
            for (int i = 0; i < kMqQueues; ++i)
            {
                if (mq_cmd[i])   delete mq_cmd[i];
                if (mq_queue[i]) delete mq_queue[i];
            }
        }
        else
        {
            Check(mq_queue[0]->GetInstanceId() != mq_queue[1]->GetInstanceId(),
                  "同物理队列的两个 wrapper 身份必须不同（身份是 wrapper 不是 VkQueue）");
            Check((VkQueue)*mq_queue[0] == (VkQueue)*mq_queue[1],
                  "g0/g1 必须真的共用同一个物理 VkQueue（否则本判据失去前提）");
            Check((VkQueue)*mq_queue[2] == (VkQueue)*mq_queue[0],
                  "compute wrapper 与 graphics 共用物理队列（引擎不暴露专用 compute 族）");

            if ((VkQueue)*mq_queue[3] == (VkQueue)*mq_queue[0])
            {
                GLogInfo(u8"[MQ] 本机无专用 transfer 族：upload 与 graphics 共用物理队列，仍按 wrapper 身份区分");
            }
            else
            {
                GLogInfo(u8"[MQ] 本机有专用 transfer 族：upload 是另一条物理队列");
            }

            MultiQueueCompletionOracle mq_oracle;
            for (int i = 0; i < kMqQueues; ++i)
                Check(mq_oracle.Add(mq_queue[i]), "四条 wrapper 都必须能登记（去重按身份）");
            Check(mq_oracle.GetCount() == static_cast<uint32>(kMqQueues), "判定器持有四个来源");

            DeferredRetirementQueue mq_retirement;
            static uint64_t mq_payload[kMqQueues];

            for (int i = 0; i < kMqQueues; ++i)
            {
                GpuSubmissionToken token;
                token.Reset();

                bool submitted = false;
                if (mq_cmd[i]->Begin())
                {
                    mq_cmd[i]->End();
                    const SubmitResult res =
                        mq_queue[i]->SubmitDetailed(mq_cmd[i], nullptr, 0, nullptr, 0);
                    submitted = res.IsSubmitted();
                    if (submitted)
                        token = res.token;
                }

                Check(submitted, "每条队列的空 CB 提交都必须成功");
                Check(token.IsValid(), "成功提交必须交出有效 token");
                Check(token.submit_serial == 1ull,
                      "四条环的首次提交序号都是 1（跨队列序号不可比的真机构造）");
                Check(token.queue_instance == mq_queue[i]->GetInstanceId(),
                      "token 身份必须等于提交它的那条 wrapper");

                MqObserved &obs = g_mq_observed[g_mq_count];
                obs.payload = &mq_payload[i];
                obs.token   = token;
                obs.queue   = mq_queue[i];
                obs.serial  = token.submit_serial;
                ++g_mq_count;

                Check(mq_retirement.Enqueue(&mq_payload[i], nullptr, ObserveMqRelease,
                                            token, "mq-retire"),
                      "四条队列的记录共用一个退役队列");
            }

            Check(mq_retirement.PendingCount() == static_cast<uint32>(kMqQueues),
                  "刚入队时四条记录都在队列里");

            // 真机上四条空提交几乎瞬时完成，「在飞」无法确定性保持；确定性的在飞控制
            // 由 CPU 场景 MQ-1/MQ-4/MQ-5 用脚本化 probe 承担。本节在真机上证明的是
            // 另一半：按真实身份路由 + 绝不跨队列比序号。

            // 只等 g0 自己的 fence ⇒ 只有 g0 的已证明水位推进到 1。
            Check(mq_queue[0]->WaitLastSubmitFence(), "g0 自己的 fence 必须能等到信号");
            Check(mq_queue[0]->GetProvenCompletedSerial() >= 1ull,
                  "g0 的已证明水位必须推进（其余三条的序号同样是 1）");

            // 缺陷复现：单来源判定器只认 g0 的身份。其余三条的 submit_serial 也是 1，
            // 若按序号跨队列比较就会被误判完成 —— 这里必须一条都放不出。
            {
                const DeviceQueueCompletionOracle single(mq_queue[0]);
                const uint64 unknown_before = mq_retirement.GetStats().unknown_kept;

                MqMarkProven();
                Check(1 == mq_retirement.Pump(&single),
                      "单来源判定器只能释放它自己那条队列的记录");
                Check(g_mq_observed[0].released, "被释放的必须是 g0 自己的记录");
                Check(g_mq_observed[0].verified_at_release,
                      "释放只能发生在该条自己的提交被证明完成之后");

                for (int i = 0; i < 4; ++i)
                {
                    MqMarkProven();
                    Check(0 == mq_retirement.Pump(&single),
                          "其余三条即使 GPU 早已做完，也不得被 g0 的水位背书");
                }

                Check(mq_retirement.PendingCount() == static_cast<uint32>(kMqQueues - 1),
                      "单来源判定器下其余三条永久滞留（静默泄漏）");
                Check(mq_retirement.GetStats().unknown_kept >= unknown_before + 12ull,
                      "其余三条每轮都计入 unknown_kept（静默泄漏的可观测信号）");

                for (int k = 1; k < kMqQueues; ++k)
                    Check(!g_mq_observed[k].released, "未登记进判定器的队列不得被释放");
            }

            // 修复：多队列判定器按真实身份路由，其余三条各自 Pending→Complete 收敛。
            for (int i = 1; i < kMqQueues; ++i)
            {
                Check(mq_queue[i]->WaitLastSubmitFence(), "每条队列自己的 fence 必须能等到信号");
                Check(mq_oracle.Query(g_mq_observed[i].token) == SubmissionCompletion::Complete,
                      "登记后该条自己的 token 必须判为 Complete");
            }

            {
                const uint64 unknown_before = mq_retirement.GetStats().unknown_kept;
                MqMarkProven();
                Check(kMqQueues - 1 == mq_retirement.Pump(&mq_oracle),
                      "换成多队列判定器后其余三条一次性各自收敛");
                Check(mq_retirement.GetStats().unknown_kept == unknown_before,
                      "已登记队列的记录不得再计 unknown_kept");
                Check(mq_retirement.PendingCount() == 0u, "四条队列各自收敛后队列清空");
            }

            MqMarkProven();
            Check(0 == mq_retirement.Pump(&mq_oracle), "清空后再泵动不得重复释放");

            for (int i = 0; i < g_mq_count; ++i)
            {
                Check(1 == g_mq_observed[i].release_times, "每条记录必须恰好释放一次");
                Check(g_mq_observed[i].verified_at_release,
                      "每条记录的释放都必须有它自己队列的完成证明");
            }

            Check(static_cast<uint64>(kMqQueues) == mq_retirement.GetStats().total_released,
                  "释放计数必须等于四条队列的提交数");

            // 未登记身份（f.queue 是真实在册的环，但没登记进本判定器）⇒ Unknown。
            {
                GpuSubmissionToken foreign;
                foreign.queue_instance    = f.queue->GetInstanceId();
                foreign.device_generation = f.queue->GetDeviceGeneration();
                foreign.submit_serial     = 1;
                foreign.fence_index       = 0;
                foreign.submitted         = 1;

                static uint64_t foreign_payload = 0;
                Check(mq_retirement.Enqueue(&foreign_payload, nullptr, ObserveMqRelease,
                                            foreign, "mq-foreign"),
                      "结构有效的未登记身份 token 允许入队");

                const uint64 unknown_before = mq_retirement.GetStats().unknown_kept;
                for (int i = 0; i < 4; ++i)
                {
                    MqMarkProven();
                    Check(0 == mq_retirement.Pump(&mq_oracle),
                          "未登记身份不得被释放（即使那是一条真实在册的环）");
                }
                Check(1u == mq_retirement.PendingCount(), "未登记身份的记录必须保留");
                Check(mq_retirement.GetStats().unknown_kept >= unknown_before + 4ull,
                      "未登记身份每轮都计入 unknown_kept");

                ValueArray<DeferredRetirementQueue::Record> left;
                mq_retirement.Drain(left);
                Check(1 == left.GetCount(), "关闭点必须能交出剩余记录用于对账");
                Check(0u == mq_retirement.PendingCount(), "Drain 后队列必须为空");
            }

            // wrapper 销毁前必须先注销来源（生命周期约束）。
            for (int i = 0; i < kMqQueues; ++i)
                Check(mq_oracle.Remove(mq_queue[i]), "销毁 wrapper 前必须注销来源");
            Check(mq_oracle.GetCount() == 0u, "注销后判定器为空");

            for (int i = 0; i < kMqQueues; ++i)
            {
                delete mq_cmd[i];
                delete mq_queue[i];
            }
        }
    }

    f.Teardown();

    Check(f.validation_errors == 0u,
          "0 Validation Error：验证层全程（含关闭路径）不得报任何错误");

    if (g_failed != 0)
    {
        GLogError(u8"=== TestDeferredRetirementGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestDeferredRetirementGPU: %d 项全部通过（真机多帧 + fence 环复用）===", g_checks);
    return 0;
}
