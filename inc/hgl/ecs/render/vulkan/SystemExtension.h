#pragma once

namespace hgl::render::vulkan
{
    class RenderCmdBuffer;
}

namespace hgl::ecs
{
    class System;

    /// Backend capability: a system that records GPU commands into a Vulkan command buffer.
    class IVulkanRenderCommandSystem
    {
    public:
        virtual ~IVulkanRenderCommandSystem() = default;
        virtual void RenderCommand(::hgl::render::vulkan::RenderCmdBuffer *cmd, float deltaTime) = 0;
    };

    bool InvokeVulkanRenderCommand(System *system,
                                   ::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                   float deltaTime);
}
