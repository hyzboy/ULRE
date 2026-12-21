#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/frame/SwapchainNextImageSystem.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include<hgl/log/Log.h>

namespace hgl::ecs
{
    SwapchainNextImageSystem::SwapchainNextImageSystem(const std::string& name)
        : RenderSystem(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderSwapchainNextImage);
    }

    void SwapchainNextImageSystem::Update(float /*deltaTime*/)
    {
        last_acquire_ok = true;

        if (!context)
            return;

        auto *render_target = context->Environment().GetRenderTarget();
        if (!render_target)
            return;

        auto *swapchain_rt = dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget*>(render_target);
        if (!swapchain_rt)
            return;

        last_acquire_ok = swapchain_rt->NextFrame();
        if (!last_acquire_ok)
        {
            LogWarningF("SwapchainNextImageSystem: Swapchain NextFrame failed");
        }
    }
}//namespace hgl::ecs
