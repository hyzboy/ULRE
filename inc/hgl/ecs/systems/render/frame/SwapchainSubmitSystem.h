#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/vk/VKSyncTrace.h>   // graph::SyncSubmitStatus（R3 结构化队列提交结果）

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
     */
    class SwapchainSubmitSystem : public RenderSystem
    {
    private:

        bool last_submit_ok = true;

        graph::SyncSubmitStatus last_queue_submit = graph::SyncSubmitStatus::Unknown;

    public:

        SwapchainSubmitSystem(const std::string& name = "SwapchainSubmitSystem");
        ~SwapchainSubmitSystem() override = default;

    public:

        void Update(float deltaTime) override;

        bool WasSuccessful() const { return last_submit_ok; }

        graph::SyncSubmitStatus LastQueueSubmit() const { return last_queue_submit; }
    };
}//namespace hgl::ecs
