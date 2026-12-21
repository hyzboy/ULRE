#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl
{
}

namespace hgl::ecs
{
    /**
     * SwapchainNextImageSystem
     *
     * Acquires the next swapchain image before BeginFrame.
     */
    class SwapchainNextImageSystem : public RenderSystem
    {
    private:

        bool last_acquire_ok = true;

    public:

        SwapchainNextImageSystem(const std::string& name = "SwapchainNextImageSystem");
        ~SwapchainNextImageSystem() override = default;

    public:

        void Update(float deltaTime) override;

        bool WasSuccessful() const { return last_acquire_ok; }
    };
}//namespace hgl::ecs
