// S3-A 的真机行为验收：提交凭据链在**真实设备**上的产生、判定与失败分支。
//
// 与 `TestSubmissionEvidenceChain`（纯源码契约、无设备）互补：
//   - 源码契约证明「实现里写的是这套语义」；
//   - 本测试证明「运行时真的是这套语义」—— token 由真实 vkQueueSubmit2 产生、
//     fence 环复用后旧凭据仍可证明完成、伪造凭据一律拒绝、
//     故障注入的驱动失败/不可判定不会被当成「未提交」。
//
// 判据（全部来自本轮 S3-A 的结论，见 plan.md §S3-A 与 TestSubmissionEvidenceChain）：
//   1. 正常提交交出有效 token；`IsSubmissionComplete(token)` 最终为真。
//   2. 身份/代际/serial 任一被改写（伪造）⇒ 一律 false，绝不猜完成。
//   3. 提交次数 > fence_count（槽位复用）后，早期 token 仍可证明完成。
//   4. `kSubmissionFaultSubmitDriverFail` ⇒ Failed（不是 NotSubmitted）、token 归零、
//      命中计数 ≥1（未命中就说明分支没走到，不得据此宣称通过）。
//   5. `kSubmissionFaultSubmitUnknown` ⇒ Unknown、token 归零、命中计数 ≥1。
//   6. `kSubmissionFaultReserveOOM` ⇒ NotSubmitted（预留被拒，驱动调用确定未发生）。
//   7. 故障序列之后，一次干净提交仍成功（没有把状态机卡死）。
//
// 无 GPU/窗口环境时记录日志并跳过（返回 0），与 TestBufferSnapshotGPU 同口径。

#include<hgl/render/vulkan/Instance.h>
#include<hgl/render/vulkan/DeviceCreator.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VKSubmitResult.h>
#include<hgl/render/vulkan/VKSubmissionFaults.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKRenderTargetData.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/core/ResourceDomain.h>
#include<hgl/sync/Mutex.h>
#include<hgl/sync/CondVar.h>
#include<hgl/thread/Thread.h>
#include<hgl/platform/Window.h>
#include<hgl/time/Time.h>
#include<hgl/utf.h>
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
            GLogError(u8"TestSubmissionEvidenceGPU 失败: %s", what);
        }
        return ok;
    }

    /// 轮询到「提交被证明完成」，最多约 5 秒。
    bool WaitProven(const Queue &queue, const GpuSubmissionToken &token)
    {
        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

    struct Fixture
    {
        Window *      win    = nullptr;
        Instance *inst = nullptr;
        Device * device = nullptr;
        Queue *  queue = nullptr;
        RenderCmdBuffer *cmd = nullptr;

        static constexpr uint32_t kFenceCount = 4;

        bool Setup()
        {
            InitNativeWindowSystem();
            win = CreateRenderWindow(OS_TEXT("TestSubmissionEvidenceGPU"));
            if (!win)
                return false;
            if (!win->Create(64, 64))
                return false;

            // 与 AppFramework 一致：调试构建的设备扩展表包含验证层提供的扩展，
            // 因此必须启用验证层，否则设备创建失败。
            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation = true;
            InitVulkanInstanceProperties();

            inst = CreateInstance(U8_TEXT("TestSubmissionEvidenceGPU"), nullptr, &cili);
            if (!inst)
                return false;

            device = CreateRenderDevice(inst, win, nullptr);
            if (!device)
                return false;

            queue = device->CreateQueue(ObjectNameBuilder("EvidenceTestQueue"), kFenceCount);
            cmd   = device->CreateRenderCommandBuffer(ObjectNameBuilder("EvidenceTestCmd"));
            return queue != nullptr && cmd != nullptr;
        }

        /// 录一个空帧并提交（真实 vkQueueSubmit2）。返回结构化结果。
        SubmitResult SubmitOnce(GpuSubmissionToken *out_token)
        {
            if (out_token)
                out_token->Reset();

            if (!cmd->Begin())
                return SubmitResult::NotSubmitted(queue ? queue->GetInstanceId() : 0,
                                                  "cmdbuf-begin-failed");

            // 只做一次无害的 begin/end：让命令缓冲非空，避免驱动优化出「空提交」
            // 这种与生产形态不同的路径。
            cmd->End();

            GpuSubmissionToken token;
            const SubmitResult res = queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
            if (res.IsSubmitted() && out_token)
                *out_token = res.token;
            return res;
        }

        void Teardown()
        {
            SubmissionFaults::Clear();

            if (device)
            {
                // 与 TestBufferSnapshotGPU 同一收尾口径：先走设备自己的静默仲裁。
                const VkResult idle = RunRawQueueOp(device->GetSubmissionTracker(),
                                                    device->GetGraphicsQueue(),
                                                    [this]() { return device->WaitIdleResult(); });
                if (idle != VK_SUCCESS && idle != VK_ERROR_DEVICE_LOST)
                    GLogWarning("[TestSubmissionEvidenceGPU] Teardown WaitIdle result=%d", int(idle));
            }

            if (cmd)   delete cmd;
            if (queue) delete queue;

            if (device)
            {
                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[TestSubmissionEvidenceGPU] 设备关闭未达终态：%s",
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
    logger::InitLogger(OS_TEXT("TestSubmissionEvidenceGPU"));

    Fixture f;
    if (!f.Setup())
    {
        GLogWarning(u8"TestSubmissionEvidenceGPU: 无可用窗口/Vulkan 设备，跳过真机验收");
        f.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    // ── 1. 正常提交：token 有效，且最终被证明完成 ──
    GpuSubmissionToken token1;
    {
        const SubmitResult res = f.SubmitOnce(&token1);

        Check(res.IsSubmitted(), "正常提交必须返回 Submitted");
        Check(token1.IsValid(), "成功提交必须交出有效 token（四元身份齐全）");
        Check(token1.queue_instance == f.queue->GetInstanceId(),
              "token 的队列身份必须来自本次提交的队列");
        Check(token1.fence_index < Fixture::kFenceCount,
              "token 的 fence 槽必须在环容量内");
        Check(WaitProven(*f.queue, token1), "token 最终必须被证明完成");
    }

    // ── 2. 伪造/过期凭据一律拒绝（不得猜完成） ──
    {
        GpuSubmissionToken forged = token1;

        forged.queue_instance = token1.queue_instance + 1u;
        Check(!f.queue->IsSubmissionComplete(forged),
              "队列身份被改写 ⇒ 必须拒绝（不能证明本队列完成）");

        forged = token1;
        forged.device_generation = token1.device_generation + 1u;
        Check(!f.queue->IsSubmissionComplete(forged),
              "设备代际被改写 ⇒ 必须拒绝（旧设备凭据不能证明本代完成）");

        forged = token1;
        forged.submit_serial = token1.submit_serial + 4096u;
        Check(!f.queue->IsSubmissionComplete(forged),
              "序号被改成越界值 ⇒ 必须拒绝");

        forged = token1;
        forged.fence_index = (token1.fence_index + 1u) % Fixture::kFenceCount;
        Check(!f.queue->IsSubmissionComplete(forged),
              "槽位与序号的对应关系被破坏 ⇒ 必须拒绝");

        GpuSubmissionToken zero;
        Check(!f.queue->IsSubmissionComplete(zero),
              "全零 token 必须拒绝（未提交不是已完成）");
    }

    // ── 3. fence 环复用 + 证据租约：早期凭据在槽位被复用后仍可证明完成 ──
    //
    // 两条必须分开断言的事实：
    //   a) 恰好再提交 fence_count 次 ⇒ 末尾提交与首次提交落在**同一个** fence 槽，
    //      这才是真正的「槽位复用」，不是凭运气；
    //   b) 复用后早期提交仍可证明完成 —— 但**前提是凭据记录还没被回收**。
    //      记录回收后 `QueryToken` 返回 Invalid（拒绝猜测），这正是
    //      `SubmissionEvidence` 租约存在的理由：持租约者禁止 tracker 回收记录。
    {
        SubmissionTracker *tracker = f.device->GetSubmissionTracker();
        Check(tracker != nullptr, "设备必须暴露提交追踪器（否则凭据无法被证明）");

        GpuSubmissionToken first = token1;
        GpuSubmissionToken last = token1;

        SubmissionEvidence lease;
        const bool leased = tracker && tracker->AcquireEvidence(first, &lease);
        Check(leased, "取证租约必须能从已完成的 token 取得");
        Check(lease.IsValid() && lease.HoldsLease(), "租约句柄必须处于持有状态");

        for (uint32_t i = 0; i < Fixture::kFenceCount; ++i)
        {
            const SubmitResult res = f.SubmitOnce(&last);
            Check(res.IsSubmitted(), "环复用期间的提交必须成功");
        }

        Check(last.submit_serial == first.submit_serial + Fixture::kFenceCount,
              "恰好再提交 fence_count 次 ⇒ 序号差必须等于环容量");
        Check(last.fence_index == first.fence_index,
              "该断言的前提：末尾提交与首次提交落在同一个 fence 槽（确实发生了复用）");

        Check(WaitProven(*f.queue, last), "末尾 token 最终必须被证明完成");

        if (leased)
        {
            Check(lease.Query() == SubmissionQueryResult::Complete,
                  "持有租约时，槽位复用后早期 token 仍必须可证明完成");
            Check(lease.GetToken().submit_serial == first.submit_serial,
                  "租约必须原样保存获取时的凭据（终生不变）");
        }

        // 复用证明同样适用于不带租约的直接查询（记录仍在窗口内时）。
        Check(f.queue->IsSubmissionComplete(first),
              "槽位复用后，早期 token 的直接查询也必须为已完成");
    }

    // ── 4. 驱动提交失败：Failed（可能已发出），token 归零，命中计数可查 ──
    {
        SubmissionFaults::Clear();
        SubmissionFaults::Arm(kSubmissionFaultSubmitDriverFail, 1);

        GpuSubmissionToken token;
        const SubmitResult res = f.SubmitOnce(&token);

        Check(SubmissionFaults::Hits(kSubmissionFaultSubmitDriverFail) >= 1,
              "注入点必须真的被走到（命中计数 ≥1，否则本用例无意义）");
        Check(!res.IsSubmitted(), "注入驱动失败 ⇒ 绝不能返回 Submitted");
        Check(res.IsFailed(), "注入驱动失败 ⇒ 必须是 Failed");
        Check(!res.IsDeterministicNotSubmitted(),
              "注入驱动失败 ⇒ 不得判为「确定未提交」（可能已部分入队）");
        Check(!token.IsValid(), "失败路径绝不能留下上一次的 token");

        SubmissionFaults::Clear();
    }

    // ── 5. 提交结果不可判定：Unknown，同样不得判为未提交 ──
    {
        SubmissionFaults::Clear();
        SubmissionFaults::Arm(kSubmissionFaultSubmitUnknown, 1);

        GpuSubmissionToken token;
        const SubmitResult res = f.SubmitOnce(&token);

        Check(SubmissionFaults::Hits(kSubmissionFaultSubmitUnknown) >= 1,
              "注入点必须真的被走到（命中计数 ≥1）");
        Check(!res.IsSubmitted(), "不可判定 ⇒ 绝不能返回 Submitted");
        Check(res.IsUnknown(), "不可判定 ⇒ 必须是 Unknown");
        Check(res.IsPossiblyIssued(),
              "不可判定 ⇒ 必须按「可能已发出」处理（禁止回退为未提交）");
        Check(!token.IsValid(), "不可判定路径绝不能交出 token");

        SubmissionFaults::Clear();
    }

    // ── 6. 预留失败：确定未提交（驱动调用未发生） ──
    {
        SubmissionFaults::Clear();
        SubmissionFaults::Arm(kSubmissionFaultReserveOOM, 1);

        GpuSubmissionToken token;
        const SubmitResult res = f.SubmitOnce(&token);

        Check(SubmissionFaults::Hits(kSubmissionFaultReserveOOM) >= 1,
              "注入点必须真的被走到（命中计数 ≥1）");
        Check(!res.IsSubmitted(), "预留失败 ⇒ 不能提交");
        Check(res.IsDeterministicNotSubmitted(),
              "预留失败发生在驱动调用之前 ⇒ 必须是「确定未提交」");
        Check(!token.IsValid(), "预留失败不得交出 token");

        SubmissionFaults::Clear();
    }

    // ── 7. 故障之后仍是干净状态：一次正常提交照常成功并可证明完成 ──
    {
        GpuSubmissionToken token;
        const SubmitResult res = f.SubmitOnce(&token);

        Check(res.IsSubmitted(), "故障序列之后必须能恢复正常提交（状态机未被卡死）");
        Check(token.IsValid(), "恢复后的提交必须交出有效 token");
        Check(WaitProven(*f.queue, token), "恢复后的 token 必须可证明完成");
        Check(SubmissionFaults::TotalHits() == 0 || SubmissionFaults::Mask() == 0,
              "验收结束时不得残留已武装的故障位");
    }

    // ── 8. 关闭在底层提交返回与 UseSet 交接之间封门时，必须等待外层租约 ──
    {
        struct HandoffBarrier
        {
            Mutex lock;
            CondVar cond;
            bool reached = false;
            bool released = false;
        } barrier;

        f.queue->SetSubmitHandoffBarrierForTesting(
            [](void *user)
            {
                auto *state = static_cast<HandoffBarrier *>(user);
                MutexLock guard(&state->lock);
                state->reached = true;
                state->cond.Broadcast();
                while (!state->released)
                    state->cond.Wait(&state->lock, 1.0);
            }, &barrier);

        struct HandoffThread final : Thread
        {
            Queue *queue = nullptr;
            RenderCmdBuffer *cmd = nullptr;
            SubmitResult result;

            bool Execute() override
            {
                result = queue->SubmitDetailed(cmd, nullptr, 0, nullptr, 0);
                return false;
            }
        } submitter;

        if (!f.cmd->Begin())
            Check(false, "交接屏障命令缓冲必须能开始录制");
        else
        {
            const uint64_t test_domain = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
            ResourceHandle<BufferObjectTag>::SlotRef slot{};
            slot.index = 1u;
            slot.generation = 1u;
            const ResourceIdentity active_use = ResourceIdentity::Of(
                ResourceHandle<BufferObjectTag>::Make(test_domain, slot));
            ResourceLease use_lease;
            Check(test_domain != kInvalidResourceDomain &&
                  f.cmd->RecordResourceUse(active_use, ResourceUsage::Read, use_lease).Ok(),
                  "交接屏障命令缓冲必须登记一个有效资源用途");
            f.cmd->End();
        }

        submitter.queue = f.queue;
        submitter.cmd = f.cmd;
        SubmissionFaults::Arm(kSubmissionFaultReserveOOM, 1u);
        Check(submitter.Start(), "交接屏障提交线程必须启动");

        {
            MutexLock guard(&barrier.lock);
            const double deadline = GetMonotonicSec() + 10.0;
            while (!barrier.reached && GetMonotonicSec() < deadline)
                barrier.cond.Wait(&barrier.lock, 0.05);
        }

        Check(barrier.reached, "必须暂停在底层提交返回与事务交接之间");
        Check(f.cmd->GetUseSet().GetActiveUseCount() == 1u,
              "交接屏障必须覆盖一个实际活跃的 ResourceUseSet");
        const DeviceRuntimeState *attr = f.device->GetDevAttr();
        attr->CloseSubmitAdmission();
        Check(!attr->WaitSubmitAdmitters(0.01),
              "交接尚未完成时关闭必须仍观察到活动提交租约");

        {
            MutexLock guard(&barrier.lock);
            barrier.released = true;
            barrier.cond.Broadcast();
        }

        Check(submitter.Join(10.0), "交接屏障提交线程必须结束");
        f.queue->SetSubmitHandoffBarrierForTesting(nullptr, nullptr);
        Check(attr->WaitSubmitAdmitters(0.5),
              "事务交接结束后提交租约必须归还");
        Check(f.cmd->RequestUseDiscard("submit-handoff-test").Ok() &&
              f.cmd->ConfirmUseDiscard("submit-handoff-test").Ok(),
              "取消事务后测试用途必须显式收敛");
        SubmissionFaults::Clear();
    }

    f.Teardown();

    // ── 9. 外层 RenderTargetData::SubmitDetailed 交接屏障：队列返回后、FrameSubmission 结算前 ──
    {
        Fixture rtd_f;
        if (rtd_f.Setup())
        {
            struct OuterBarrier
            {
                Mutex lock;
                CondVar cond;
                bool reached = false;
                bool released = false;
            } barrier;

            struct TestRenderTargetData : RenderTargetData
            {
                using RenderTargetData::TxOwner;
                using RenderTargetData::TxEnsure;
                using RenderTargetData::TxOpen;
                using RenderTargetData::TxMarkEnd;
                using RenderTargetData::TxRetireAll;
                using RenderTargetData::TxDestroy;
            } rtd;
            rtd.device = rtd_f.device;
            rtd.slot_count = 1u;
            rtd.slot_index = 0u;
            rtd.queues = &rtd_f.queue;
            rtd.cmd_bufs = &rtd_f.cmd;

            Check(rtd.TxEnsure(), "RTD 交接测试必须分配 FrameSubmission 槽位");
            rtd.TxOpen(0u);
            if (FrameSubmission *tx = rtd.GetTx())
            {
                const uint64_t rtd_domain = GetResourceDomainRegistry().Allocate(
                    ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
                ResourceHandle<BufferObjectTag>::SlotRef slot{};
                slot.index = 2u;
                slot.generation = 1u;
                const ResourceIdentity rtd_key = ResourceIdentity::Of(
                    ResourceHandle<BufferObjectTag>::Make(rtd_domain, slot));
                ResourceLease tx_lease;
                Check(rtd_domain != kInvalidResourceDomain &&
                      tx->AcquireResource(rtd_key, rtd.TxOwner(), ResourceUsage::Write, tx_lease).Ok(),
                      "RTD 交接测试必须登记资源引用以激活外层事务预留");
            }
            Check(rtd_f.cmd->Begin() && rtd_f.cmd->End(),
                  "RTD 交接测试命令缓冲必须能完成录制");
            rtd.TxMarkEnd(true, "rtd-handoff");

            rtd.SetSubmitHandoffBarrierForTesting(
                [](void *user)
                {
                    auto *state = static_cast<OuterBarrier *>(user);
                    MutexLock guard(&state->lock);
                    state->reached = true;
                    state->cond.Broadcast();
                    while (!state->released)
                        state->cond.Wait(&state->lock, 1.0);
                }, &barrier);

            struct RtdSubmitThread final : Thread
            {
                RenderTargetData *rtd = nullptr;
                SubmitResult result;

                bool Execute() override
                {
                    result = rtd->SubmitDetailed(nullptr, 0u, nullptr);
                    return false;
                }
            } submitter;

            submitter.rtd = &rtd;
            Check(submitter.Start(), "RTD 交接屏障提交线程必须启动");

            {
                MutexLock guard(&barrier.lock);
                const double deadline = GetMonotonicSec() + 10.0;
                while (!barrier.reached && GetMonotonicSec() < deadline)
                    barrier.cond.Wait(&barrier.lock, 0.05);
            }

            Check(barrier.reached, "RTD 必须停在队列返回与 FrameSubmission 结算之间");
            const DeviceRuntimeState *rtd_attr = rtd_f.device->GetDevAttr();
            rtd_attr->CloseSubmitAdmission();
            Check(!rtd_attr->WaitSubmitAdmitters(0.01),
                  "队列返回后 FrameSubmission 尚未结算时，外层租约仍必须阻塞关闭");

            {
                MutexLock guard(&barrier.lock);
                barrier.released = true;
                barrier.cond.Broadcast();
            }

            Check(submitter.Join(10.0), "RTD 交接屏障提交线程必须结束");
            rtd.SetSubmitHandoffBarrierForTesting(nullptr, nullptr);
            Check(submitter.result.IsSubmitted(), "RTD 外层提交必须成功");
            Check(rtd_attr->WaitSubmitAdmitters(0.5),
                  "FrameSubmission 结算完成后外层租约必须归还");
            Check(rtd.GetTx() && rtd.GetTx()->GetState() == FrameSubmissionState::Submitted,
                  "结算完成后 FrameSubmission 状态必须推进为 Submitted");

            rtd_f.device->WaitIdle();
            rtd.TxRetireAll("rtd-handoff-done");
            rtd.TxDestroy();
            rtd.queues = nullptr;
            rtd.cmd_bufs = nullptr;
        }
        rtd_f.Teardown();
    }

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSubmissionEvidenceGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestSubmissionEvidenceGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
