#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/render/vulkan/VKSyncTrace.h>   // ::hgl::render::vulkan::SyncSubmitStatus（R3 结构化队列提交结果）
#include<hgl/render/vulkan/VKSubmitResult.h> // ::hgl::render::vulkan::SubmitResult（R3-B：队列提交的结构化结果通道）
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl
{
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
     * R3-D：交换链路径已接线 `::hgl::render::vulkan::IRenderTarget::SubmitDetailed`，因此这里承载的是
     * `Queue::SubmitDetailed` 的确定性结果（含 reason），不再由适配层推导；
     * `WasSuccessful()` = `IsSubmitted() && LastPresentOk()`，与历史 bool 语义一致。
     */
    class SwapchainSubmitSystem : public RenderSystem
    {
    private:

        bool last_submit_ok = true;

        ::hgl::render::vulkan::SyncSubmitStatus last_queue_submit = ::hgl::render::vulkan::SyncSubmitStatus::Unknown;

        ::hgl::render::vulkan::SubmitResult last_submit_result;

    public:

        explicit SwapchainSubmitSystem(const AnsiString& name = "SwapchainSubmitSystem");
        ~SwapchainSubmitSystem() override = default;

    public:

        void Update(float deltaTime) override;

        bool WasSuccessful() const { return last_submit_ok; }

        ::hgl::render::vulkan::SyncSubmitStatus LastQueueSubmit() const { return last_queue_submit; }

        /// R3-B：最近一次队列提交的结构化结果（含 token 与可审计 reason）
        const ::hgl::render::vulkan::SubmitResult& LastSubmitResult() const { return last_submit_result; }
    };
}//namespace hgl::ecs
