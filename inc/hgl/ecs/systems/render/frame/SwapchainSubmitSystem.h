#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/vk/VKSyncTrace.h>   // graph::SyncSubmitStatus（R3 结构化队列提交结果）
#include<hgl/vk/VKSubmitResult.h> // graph::SubmitResult（R3-B：队列提交的结构化结果通道）

namespace hgl
{
    namespace graph
    {
        class IRenderTarget;
    }
}

namespace hgl::ecs
{
    /**
     * SwapchainSubmitSystem
     *
     * Submits the frame to the render target (swapchain present).
     *
     * R3：`WasSuccessful()` 保持"综合帧结果"（队列+present）历史语义；
     * `LastQueueSubmit()` 单独给出 vkQueueSubmit 的真实结果，
     * 供 trace、剔除历史提交与 R2 状态发布作为事实来源。
     *
     * R3-B：`LastSubmitResult()` 给出同一事实的结构化版本（status/token/reason/identity）。
     * 当前由适配层从 `Submit()` 的返回值 + RT 已发布的队列状态/token 推导（一次提交、
     * 一份证据，不做事后重组）；R3-C/R3-D 接线 `IRenderTarget::SubmitDetailed` 后
     * 直接承载确定性 reason。
     */
    class SwapchainSubmitSystem : public RenderSystem
    {
    private:

        bool last_submit_ok = true;

        graph::SyncSubmitStatus last_queue_submit = graph::SyncSubmitStatus::Unknown;

        graph::SubmitResult last_submit_result;

    public:

        explicit SwapchainSubmitSystem(const AnsiString& name = "SwapchainSubmitSystem");
        ~SwapchainSubmitSystem() override = default;

    public:

        void Update(float deltaTime) override;

        bool WasSuccessful() const { return last_submit_ok; }

        graph::SyncSubmitStatus LastQueueSubmit() const { return last_queue_submit; }

        /// R3-B：最近一次队列提交的结构化结果（含 token 与可审计 reason）
        const graph::SubmitResult& LastSubmitResult() const { return last_submit_result; }
    };
}//namespace hgl::ecs
