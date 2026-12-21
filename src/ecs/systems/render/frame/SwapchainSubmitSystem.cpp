#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/frame/SwapchainSubmitSystem.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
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
        last_queue_submit = ::hgl::render::vulkan::SyncSubmitStatus::Unknown;
        last_submit_result.Clear();

        if (!context)
            return;

        auto *render_target = context->Environment().GetRenderTarget();
        if (!render_target)
            return;

        // A1：等待列表由 RenderTo 按当前 RT 语义准备
        //     （离屏 pass 等主帧车道；主帧等本帧各离屏 RT 的车道值）
        uint32_t wait_count = 0;
        const ::hgl::render::vulkan::SemaphoreSubmit *waits = context->Runner().TakeSubmitWaits(
            wait_count, render_target->IsSwapchain());

        /* R3-D：一次调用同时拿到「综合帧结果」与结构化证据（不再走 FromLegacy 适配层）。
         * `SubmitDetailed` 内部就是 `Submit()`：交换链实现用
         * `Queue::SubmitDetailed` 分类（Submitted / 确定未提交 / 可能已发出），
         * present 结果单独放在 `LastPresentOk()`（A3）。
         * 旧的 bool 综合语义 = 队列已提交 且 present 未否定本帧。
         * 绝不能再补一次 `Submit()` —— 那是重复提交。 */
        last_submit_result = render_target->SubmitDetailed(waits, wait_count);
        last_queue_submit  = last_submit_result.status;
        last_submit_ok     = last_submit_result.IsSubmitted() &&
                             render_target->LastPresentOk();

        if (!last_submit_ok)
        {
            LogWarningF("SwapchainSubmitSystem: RenderTarget submit failed (queue={} reason={})",
                       ::hgl::render::vulkan::SubmitStatusName(last_submit_result.status),
                       last_submit_result.reason ? last_submit_result.reason : "-");
        }
    }
}//namespace hgl::ecs
