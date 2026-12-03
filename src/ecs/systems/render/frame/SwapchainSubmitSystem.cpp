#include<hgl/ecs/systems/render/frame/SwapchainSubmitSystem.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/log/Log.h>

namespace hgl::ecs
{
    SwapchainSubmitSystem::SwapchainSubmitSystem(const AnsiString& name)
        : RenderSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderSubmit);
    }

    void SwapchainSubmitSystem::Update(float /*deltaTime*/)
    {
        last_submit_ok = true;
        last_queue_submit = graph::SyncSubmitStatus::Unknown;
        last_submit_result.Clear();

        if (!context)
            return;

        auto *render_target = context->Environment().GetRenderTarget();
        if (!render_target)
            return;

        // A1：等待列表由 RenderTo 按当前 RT 语义准备
        //     （离屏 pass 等主帧车道；主帧等本帧各离屏 RT 的车道值）
        uint32_t wait_count = 0;
        const graph::SemaphoreSubmit *waits = context->Runner().TakeSubmitWaits(
            wait_count, render_target->IsSwapchain());

        last_submit_ok = render_target->Submit(waits, wait_count);
        // R3：队列提交真实结果与综合结果分开记账（present 失败不回退"已提交"事实）
        last_queue_submit = render_target->LastQueueSubmitStatus();

        // R3-B：同一次提交的结构化结果。证据取自本次 Submit 期间 RT 发布的队列状态与
        // token（提交成功瞬间成对发布），不做 GetQueue()/计数的事后重组。
        const graph::GpuSubmissionToken &submission = render_target->GetLastQueueSubmission();
        last_submit_result = graph::SubmitResult::FromLegacy(
            last_submit_ok, last_queue_submit, submission,
            submission.queue_instance, "swapchain-submit-adapter");

        if (!last_submit_ok)
        {
            LogWarning("SwapchainSubmitSystem: RenderTarget submit failed (queue=%s reason=%s)",
                       graph::SubmitStatusName(last_submit_result.status),
                       last_submit_result.reason ? last_submit_result.reason : "-");
        }
    }
}//namespace hgl::ecs
