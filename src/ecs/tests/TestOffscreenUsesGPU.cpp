// TestOffscreenUsesGPU.cpp — rh6-offscreen：离屏提交的完成回报与用途收敛真机验收
//
// 被测实现：`::hgl::render::vulkan::RenderTargetData::TxConvergeUseSet`（槽复用与 Clear 两条路径），
//           以及它在 `BeginRender` / `Clear` 中的接线（跑生产同一份代码）。
//
// 背景（本节点修复的真实缺口）：离屏提交经 `Queue::SubmitDetailed` 会把命令单元的
// 用途集合自动绑定到真实提交凭据（UseSetSubmitGroup::Commit），但**完成之后没有任何人
// 回报**。于是同一帧槽第二次 `BeginRender` 时，`CommandBuffer::Begin()` 里的
// `ConfirmReset("cmd-begin")` 因「在飞未证明」被拒 ⇒ 集合停在 Submitted、不再 Open/
// BeginRecording ⇒ 新一轮 `RecordResourceUse` 全部 not-recording 被拒。生产后果：
// rh6-shadow 的阴影登记从同一槽位第二轮起静默失效（dirty-rect 多 strip、跨帧复用都命中）。
//
// 本用例证明什么（真机、真实提交、**不做任何手动回报/手动 reset**）：
//   1. OS-1 多轮 `BeginRender → 登记 → EndRender → SubmitDetailed → 等完成`，轮数超过
//      帧槽数使槽位必然复用；每一轮集合都必须是 Recording、用途从零开始、登记必须成功。
//      修复前：槽位复用的那一轮集合停在 Submitted，本相位必红。
//   2. OS-2 只登记不提交的槽位复用走丢弃协议，新一轮同样从零开始（不得把未提交当已完成）；
//   3. OS-3 同一凭据的重复回报必须幂等（Already 视为成功，收敛实现靠它安全重入），
//      完成证明本身不释放用途；reset 之后同一凭据的迟到回报必须仍幂等
//      （Already/already-settled，有界收据环），但**不得**被当成新的完成、不得复活用途；
//   4. OS-4 未知提交凭据的回报必须 Invalid/unknown-submission 且**不释放任何用途**；
//   5. OS-5 带未回报在飞提交的目标销毁（Clear 路径）必须收敛：事务审计引用回到基线，
//      设备关闭终态成功，全程零 validation 错误。
//
// 本用例**不**证明什么（诚实边界，见 doc/resource-handle-r6-offscreen.md）：
//   * 不执行真实绘制（无 mesh 管线 / 无 .spv）：命令缓冲里只有附件布局与空 pass；
//   * 不覆盖交换链路径：`SwapchainRenderTarget` 有一份同构的收敛实现，其用途完成回报
//     缺口不在本节点范围内（见文档 §6）；
//   * 不证明「在飞未证明时拒绝 reset」的时序：真机提交完成过快，无法稳定构造未完成窗口，
//     该口径由既有 ResourceUseSet 用例与 BO-36 源码钉承担。
//
// 运行：`TestOffscreenUsesGPU`，退出码 0 = 全部通过；无设备/无窗口环境自行跳过并返回 0。

#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/DeviceCreator.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSubmitResult.h>
#include <hgl/render/vulkan/VKSubmissionFaults.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKOffscreenRenderTarget.h>
#include <hgl/render/vulkan/VKRenderTargetData.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/scene/render/RenderTargetDesc.h>
#include <hgl/scene/render/RenderTargetObserver.h>
#include <hgl/ecs/support/render/ShadowPassUse.h>
#include <hgl/platform/Window.h>
#include <hgl/time/Time.h>
#include <hgl/type/String.h>
#include <hgl/type/Smart.h>
#include <hgl/utf.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "TestVKValidationCount.h"

#include <cstdint>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;
using hgl::ecs::RecordShadowTargetUses;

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

    bool ReasonIs(const FrameDiag &diag, const char *expect)
    {
        return diag.reason == expect || AnsiString(diag.reason) == AnsiString(expect);
    }

    /// 离屏目标创建要求非空观察者（生产是 ECSContext）。本用例不建世界。
    class SilentObserver final : public RenderTargetObserver
    {
    public:
        void OnSwapchainTargetChanged(IRenderTarget *) override {}
        void OnRenderTargetResized(IRenderTarget *, uint32_t, uint32_t) override {}
    };

    struct DeviceProbe
    {
        Window *win = nullptr;
        Instance *inst = nullptr;
        Device *device = nullptr;
        vk_validation_test::ValidationCountOut *validation = nullptr;
        uint32_t validation_errors = 0;

        bool Setup()
        {
            InitNativeWindowSystem();

            win = CreateRenderWindow(OS_TEXT("TestOffscreenUsesGPU"));
            if (!win || !win->Create(64, 64))
                return false;

            CreateInstanceLayerInfo cili{};
            cili.lunarg.standard_validation = true;
            cili.khronos.validation         = true;

            InitVulkanInstanceProperties();

            validation = new vk_validation_test::ValidationCountOut;
            inst = CreateInstance(U8_TEXT("TestOffscreenUsesGPU"), validation, &cili);
            if (!inst)
            {
                delete validation;
                validation = nullptr;
                return false;
            }

            device = CreateRenderDevice(inst, win, nullptr);
            return device != nullptr;
        }

        void Teardown()
        {
            if (device)
            {
                SubmissionFaults::Clear();
                RunRawQueueOp(device->GetSubmissionTracker(), device->GetGraphicsQueue(),
                              [this] { return device->WaitIdleResult(); });

                const DeviceCloseReport report = device->Close(DeviceClosePolicy::Default());
                Check(report.IsTerminalSuccess(), "设备关闭必须终态成功（离屏目标与命令单元已全部归还）");
                if (!report.IsTerminalSuccess())
                    GLogError(u8"[CLOSE] %s", report.ToString().c_str());

                delete device;
                device = nullptr;
            }

            if (validation) validation_errors = validation->TotalErrors();

            if (inst) { delete inst; inst = nullptr; }
            if (win)  { delete win;  win  = nullptr; }
        }
    };

    bool WaitProven(hgl::render::vulkan::Queue &queue, const GpuSubmissionToken &token)
    {
        if (!token.IsValid())
            return false;

        for (int i = 0; i < 500; ++i)
        {
            if (queue.IsSubmissionComplete(token))
                return true;
            SleepSecond(0.01);
        }
        return false;
    }

    /// 一轮真实离屏帧：BeginRender → 登记附件写用途 → EndRender → 提交 → 等完成。
    /// **刻意不做 ReportCompletion / ConfirmUseReset**：那正是生产路径的形态，
    /// 收敛必须由 RenderTargetData 自己在槽复用/关闭时完成。
    bool RunUnreportedRound(IRenderTarget *rt, hgl::render::vulkan::Queue &queue, GpuSubmissionToken &token)
    {
        RenderCmdBuffer *cmd = rt->BeginRender();
        hgl::render::vulkan::Queue *submit_queue = rt->GetQueue();
        if (!Check(cmd != nullptr && submit_queue != nullptr, "OS-1 离屏目标必须可 BeginRender"))
            return false;

        ResourceUseSet &us = cmd->GetUseSet();
        if (!Check(ResourceUseSetState::Recording == us.GetState(),
                   "OS-1 槽复用后用途集合必须重新进入 Recording（上一轮完成必须已被回报）"))
            return false;
        if (!Check(0u == us.GetActiveUseCount(), "OS-1 新一轮用途集合必须从零开始"))
            return false;

        uint32_t refused = 9;
        const FrameDiag diag = RecordShadowTargetUses(cmd, rt, &refused);
        if (!Check(diag.Ok() && 0u == refused, "OS-1 槽复用后必须能重新登记附件写用途"))
            return false;

        rt->EndRender();
        if (!Check(!cmd->IsBegin(), "OS-1 离屏帧必须可结束录制"))
            return false;

        const SubmitResult res = rt->SubmitDetailed();
        if (!Check(res.IsSubmitted() && res.token.IsValid(), "OS-1 离屏帧真实提交必须成功并带凭据"))
            return false;
        if (!Check(WaitProven(*submit_queue, res.token), "OS-1 离屏提交必须可证明完成"))
            return false;

        token = res.token;
        return true;
    }

    // ── OS-1：多轮无手动收敛，槽位必然复用 ────────────────────────────────────
    bool PhaseSlotReuse(IRenderTarget *rt, hgl::render::vulkan::Queue &queue)
    {
        // 轮数远超帧槽数（离屏帧槽 <= 4），保证每个槽都被复用到；同时用命令缓冲指针
        // 识别「真的复用了同一槽」，避免把结论建立在假设的槽数上。
        const int kRounds = 8;
        RenderCmdBuffer *seen[kRounds] = {};
        int reused = 0;

        for (int round = 0; round < kRounds; ++round)
        {
            GpuSubmissionToken token;
            if (!RunUnreportedRound(rt, queue, token))
                return false;

            RenderCmdBuffer *cmd = rt->GetRenderCmdBuffer();
            for (int i = 0; i < round; ++i)
                if (seen[i] == cmd)
                    ++reused;
            seen[round] = cmd;

            ResourceUseSetReport rep{};
            cmd->GetUseSet().GetReport(rep);
            if (!Check(1u <= rep.submits_bound, "OS-1 提交必须把用途集合绑定到真实凭据"))
                return false;
            if (!Check(1u == rep.submits_live && 2u == rep.uses_active,
                       "OS-1 未回报前用途与提交必须仍保活（不得提前销账）"))
                return false;
        }

        return Check(reused > 0, "OS-1 必须真的发生过帧槽复用（否则本相位没有覆盖到缺口）");
    }

    // ── OS-2：只登记不提交的槽位复用（丢弃协议）────────────────────────────────
    bool PhaseUnsubmittedReuse(IRenderTarget *rt)
    {
        for (int round = 0; round < 8; ++round)
        {
            RenderCmdBuffer *cmd = rt->BeginRender();
            if (!Check(cmd != nullptr, "OS-2 未提交槽位必须可再次 BeginRender"))
                return false;

            ResourceUseSet &us = cmd->GetUseSet();
            if (!Check(ResourceUseSetState::Recording == us.GetState(),
                       "OS-2 未提交槽复用后集合必须处于 Recording"))
                return false;
            if (!Check(0u == us.GetActiveUseCount(), "OS-2 未提交槽复用后用途必须从零开始"))
                return false;

            uint32_t refused = 9;
            const FrameDiag diag = RecordShadowTargetUses(cmd, rt, &refused);
            if (!Check(diag.Ok() && 0u == refused, "OS-2 未提交槽复用后必须能重新登记"))
                return false;

            rt->EndRender();
            if (!Check(!cmd->IsBegin(), "OS-2 未提交轮次必须可结束录制"))
                return false;
        }
        return true;
    }

    // ── OS-3：同一凭据的重复回报必须幂等（收敛实现依赖这条口径）─────────────────
    bool PhaseIdempotent(IRenderTarget *rt, hgl::render::vulkan::Queue &queue)
    {
        GpuSubmissionToken token;
        if (!RunUnreportedRound(rt, queue, token))
            return false;

        // 这里刻意手动回报：本相位测的是「重复回报」的语义本身，而不是自动收敛的接线
        // （接线由 OS-1 覆盖）。生产收敛路径正是靠 Already 被视为成功才能安全重入。
        RenderCmdBuffer *cmd = rt->GetRenderCmdBuffer();
        ResourceUseSet &us = cmd->GetUseSet();

        const FrameDiag first = us.ReportCompletion(token.queue_instance, token.submit_serial,
                                                    DependencyCompletion::Complete);
        if (!Check(first.Ok(), "OS-3 首次完成回报必须成功"))
            return false;

        const FrameDiag again = us.ReportCompletion(token.queue_instance, token.submit_serial,
                                                    DependencyCompletion::Complete);
        Check(again.Ok() && ReasonIs(again, "already-complete"),
              "OS-3 同一凭据的重复回报必须 Already 且被视为成功（幂等）");

        ResourceUseSetReport rep{};
        us.GetReport(rep);
        Check(0u == rep.submits_live, "OS-3 幂等回报后不得残留在飞提交");
        Check(2u == rep.uses_active, "OS-3 完成证明本身不释放用途（resubmittable 保活）");
        Check(cmd->ConfirmUseReset("bench-offscreen-idempotent").Ok(),
              "OS-3 已证明完成的用途必须可由所有者确认 reset");
        Check(0u == us.GetActiveUseCount(), "OS-3 确认 reset 后用途必须归零");

        // reset 之后同一凭据的迟到回报：本集合保留**有界**已结算收据（见
        // `ResourceUseSet::SettledReceipt`），用于让「reset 之后的迟到回报」得到幂等
        // 结论，而不是把已经证明完成的提交误判成未完成。安全性要求因此是：
        //   · 不得被当成一次**新的**完成（不是 Ok），
        //   · 不得释放/复活任何用途（不得伪证成功）。
        const FrameDiag stale = us.ReportCompletion(token.queue_instance, token.submit_serial,
                                                    DependencyCompletion::Complete);
        Check(FrameSubmitStatus::Already == stale.status && ReasonIs(stale, "already-settled"),
              "OS-3 reset 后同一凭据的迟到回报必须 Already/already-settled（有界收据，非新完成）");
        Check(0u == us.GetActiveUseCount(), "OS-3 迟到回报不得复活已释放的用途");

        ResourceUseSetReport stale_report{};
        us.GetReport(stale_report);
        Check(0u == stale_report.submits_live, "OS-3 迟到回报不得产生在飞提交");
        return true;
    }

    // ── OS-4：未知凭据 / 零队列身份必须 fail-closed，且不释放任何用途 ───────────
    bool PhaseUnknown(Device *device, IRenderTarget *rt, uint64_t queue_id)
    {
        RenderCmdBuffer *cmd = device->CreateRenderCommandBuffer(ObjectNameBuilder("OffscreenUnknownCmd"));
        if (!Check(cmd != nullptr, "OS-4 必须能创建独立命令缓冲"))
            return false;

        bool ok = Check(cmd->Begin(), "OS-4 独立命令缓冲必须可 Begin");
        ResourceUseSet &us = cmd->GetUseSet();

        uint32_t refused = 9;
        const FrameDiag reg = RecordShadowTargetUses(cmd, rt, &refused);
        ok = Check(reg.Ok() && 0u == refused, "OS-4 必须能先登记附件写用途") && ok;

        const uint32_t before = us.GetActiveUseCount();
        const FrameDiag unknown = us.ReportCompletion(queue_id, 100000u,
                                                      DependencyCompletion::Complete);
        ok = Check(FrameSubmitStatus::Invalid == unknown.status && ReasonIs(unknown, "unknown-submission"),
                   "OS-4 未知提交凭据必须 Invalid/unknown-submission") && ok;
        ok = Check(before == us.GetActiveUseCount(), "OS-4 未知凭据回报不得释放任何用途") && ok;

        const FrameDiag zero = us.ReportCompletion(0u, 1u, DependencyCompletion::Complete);
        ok = Check(FrameSubmitStatus::Invalid == zero.status && ReasonIs(zero, "zero-queue"),
                   "OS-4 零队列身份必须 Invalid/zero-queue") && ok;
        ok = Check(before == us.GetActiveUseCount(), "OS-4 零队列回报不得释放任何用途") && ok;

        ok = Check(cmd->End(), "OS-4 独立命令缓冲必须可 End") && ok;
        ok = Check(cmd->ConfirmUseReset("bench-offscreen-unsubmitted").Ok(),
                   "OS-4 只登记未提交的用途必须可由所有者确认 reset") && ok;
        ok = Check(0u == us.GetActiveUseCount(), "OS-4 确认 reset 后用途必须归零") && ok;

        delete cmd;
        return ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestOffscreenUsesGPU"));

    DeviceProbe probe;
    if (!probe.Setup())
    {
        GLogWarning(u8"无可用 Vulkan 设备/窗口，跳过真机验收");
        probe.Teardown();
        return 77;   // 环境缺失：CTest SKIP，绝不计通过
    }

    SilentObserver observer;
    hgl::AutoDelete<GraphicsContext> graphics{ new GraphicsContext(probe.device) };

    auto close_terminal = [&probe, &graphics]() -> bool
    {
        if (probe.device)
        {
            DeviceCloseReport step;
            Check(probe.device->PrepareCloseGate(DeviceClosePolicy::Default()).status != DeviceCloseStatus::Error, "设备预检门不得以 Error 结束");
            Check(probe.device->CloseStopAdmissions(step), "关闭必须关闭提交准入");
            Check(probe.device->CloseResolveRecorded(step), "关闭必须解析已录制命令单元");
            Check(probe.device->CloseDrainSubmitted(DeviceClosePolicy::Default(), step), "关闭必须排空已提交工作");
            Check(probe.device->CloseQuiesce(step), "关闭必须证明静默");
        }

        for (int attempt = 0; attempt < 3 && !graphics->IsClosed(); ++attempt)
            graphics->Close();

        if (graphics->IsClosed())
            return true;

        const DeviceCloseReport &report = graphics->GetCloseReport();
        GLogError(u8"rh6-offscreen 关闭未到终态：status=%d stage=%d，丢弃上下文所有权以免中止套件",
                  static_cast<int>(report.status), static_cast<int>(report.stage));
        graphics.Discard();
        return false;
    };

    int exit_code = 1;
    do
    {
        if (!Check(graphics->Initialize(), "设备已就位，GraphicsContext::Initialize() 必须完成"))
            break;

        GraphicsContext *gc = graphics;
        RenderTargetManager *rtm = new RenderTargetManager(
            gc, &observer,
            graphics->GetTextureManager(), graphics->GetRenderPassManager());
        if (!Check(graphics->GetModuleManager()->Register(rtm), "RenderTargetManager 必须注册成功"))
            break;

        const int64_t audit_baseline = RenderTargetData::GetAuditResourceRefs();

        RenderTargetOwnership rt = rtm->Create(RenderTargetDesc::OffscreenColorDepth(
            64, 64, AnsiString("OffscreenUsesProbe")));
        if (!Check(rt && rt->GetColorTexture(0) && rt->GetDepthTexture(),
                   "离屏颜色+深度目标必须创建成功且两类附件齐备"))
            break;

        hgl::render::vulkan::Queue *queue = rt->GetQueue();
        if (!Check(queue != nullptr, "离屏目标必须自带提交队列"))
            break;

        if (!Check(PhaseSlotReuse(rt.get(), *queue), "OS-1 无手动收敛的多轮槽复用必须闭环"))
            break;
        if (!Check(PhaseUnsubmittedReuse(rt.get()), "OS-2 未提交槽复用必须走丢弃协议并从零开始"))
            break;
        if (!Check(PhaseIdempotent(rt.get(), *queue), "OS-3 自动收敛后的重复回报必须幂等"))
            break;
        if (!Check(PhaseUnknown(probe.device, rt.get(), queue->GetInstanceId()),
                   "OS-4 未知凭据必须 fail-closed 且不销账"))
            break;

        // OS-4b：PerFrame 附件组：两个在途槽必须拥有独立附件，仍可正常轮转提交/收敛。
        {
            RenderTargetDesc per_frame_desc = RenderTargetDesc::OffscreenColorOnly(
                32, 32, AnsiString("OffscreenUsesProbe.PerFrame"));
            per_frame_desc.slot_count = 2;
            per_frame_desc.attachment_mode = RenderTargetAttachmentMode::PerFrame;

            RenderTargetOwnership per_frame_rt = rtm->Create(per_frame_desc);
            auto *per_frame_target = per_frame_rt
                ? dynamic_cast<OffscreenRenderTarget *>(per_frame_rt.get()) : nullptr;
            if (!Check(per_frame_target && per_frame_target->GetAttachmentFrameCount() == 2u,
                       "OS-4b PerFrame 目标必须创建两组附件"))
                break;
            if (!Check(per_frame_target->GetFrameColorTexture(0)
                       && per_frame_target->GetFrameColorTexture(1)
                       && per_frame_target->GetFrameColorTexture(0)
                          != per_frame_target->GetFrameColorTexture(1),
                       "OS-4b PerFrame 目标不同槽必须使用独立颜色纹理"))
                break;

            bool rounds_ok = true;
            for (int round = 0; round < 4; ++round)
            {
                GpuSubmissionToken token;
                if (!RunUnreportedRound(per_frame_rt.get(), *per_frame_rt->GetQueue(), token))
                {
                    rounds_ok = false;
                    break;
                }
            }
            Check(rounds_ok, "OS-4b PerFrame 目标多轮提交与槽复用必须成功");
            per_frame_rt.reset();
            if (probe.device)
                probe.device->WaitIdleResult();
            {
                TrackerCompletionOracle oracle(probe.device ? probe.device->GetSubmissionTracker() : nullptr);
                rtm->PumpRenderTargetRetirement(&oracle);
            }
            if (!rounds_ok)
                break;
        }

        // OS-4c：离屏 RT 数量不受旧的全局帧槽带（4 条）限制。
        {
            RenderTargetOwnership overflow_rt[6];
            bool created_all = true;
            for (uint32_t i = 0; i < 6; ++i)
            {
                if (i < 4)
                {
                    // 四个与 CSM 级联同形的纯深度阴影目标。
                    overflow_rt[i] = rtm->Create(RenderTargetDesc::OffscreenDepthOnly(
                        16, 16, AnsiString("OffscreenUsesProbe.CsmCascade") + AnsiString::numberOf(i)));
                    if (!overflow_rt[i] || !overflow_rt[i]->GetDepthTexture())
                        created_all = false;
                }
                else
                {
                    overflow_rt[i] = rtm->Create(RenderTargetDesc::OffscreenColorOnly(
                        16, 16, AnsiString("OffscreenUsesProbe.Extra") + AnsiString::numberOf(i)));
                    if (!overflow_rt[i] || !overflow_rt[i]->GetColorTexture(0))
                        created_all = false;
                }
            }
            Check(created_all, "OS-4c 四级 CSM 同形深度目标与额外离屏 RT 必须可同时创建（超旧 4 槽上限）");
            for (uint32_t i = 0; i < 6; ++i)
                overflow_rt[i].reset();
            if (probe.device)
                probe.device->WaitIdleResult();
            {
                TrackerCompletionOracle oracle(probe.device ? probe.device->GetSubmissionTracker() : nullptr);
                rtm->PumpRenderTargetRetirement(&oracle);
            }
            if (!created_all)
                break;
        }

        // OS-5：带「已提交未回报」用途的目标直接销毁 ⇒ Clear 路径必须自己收敛。
        {
            GpuSubmissionToken token;
            if (!Check(RunUnreportedRound(rt.get(), *queue, token), "OS-5 关闭前必须留下一轮未回报提交"))
                break;

            rt.reset();     // RT-2：提交凭据在手 ⇒ 入延迟队列（不再同步 WaitIdle）

            // RT-2：Destroy 不再同步等待设备，回收由帧边界泵按完成证明推进。
            // 本用例显式制造完成证明，再泵一次 —— 语义与旧「Destroy 内 WaitIdle」等价，
            // 但证明来源是目标的真实提交凭据，而不是一次全设备停顿。
            if (probe.device)
                probe.device->WaitIdleResult();

            {
                TrackerCompletionOracle oracle(probe.device ? probe.device->GetSubmissionTracker() : nullptr);
                Check(rtm->PumpRenderTargetRetirement(&oracle) >= 1,
                      "OS-5 完成证明到位后帧边界泵必须回收目标");
            }

            Check(audit_baseline == RenderTargetData::GetAuditResourceRefs(),
                  "OS-5 目标销毁后事务审计引用必须回到基线（关闭路径不得残留引用）");
        }

        if (0 == g_failed)
            GLogInfo(u8"[rh6-offscreen] 离屏完成回报与用途收敛：槽复用 / 丢弃 / 幂等 / 未知凭据 / 关闭全部通过");
        exit_code = (0 == g_failed) ? 0 : 1;
    } while (false);

    Check(close_terminal(), "上下文必须关闭到终态");
    probe.Teardown();
    Check(0u == probe.validation_errors, "全程不得出现 Vulkan validation 错误");

    if (0 == g_failed && 0 == exit_code)
    {
        GLogInfo(u8"=== TestOffscreenUsesGPU: %d 项全部通过（真实设备） ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestOffscreenUsesGPU: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}