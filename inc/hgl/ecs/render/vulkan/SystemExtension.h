#pragma once

namespace hgl::render::vulkan
{
    class RenderCmdBuffer;
}

namespace hgl::ecs
{
    class System;
    class SystemRegistry;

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

    /// Backend capability: a system that caches state dereferencing render pipelines.
    class IVulkanPipelineDependentSystem
    {
    public:
        virtual ~IVulkanPipelineDependentSystem() = default;
        virtual void ReleasePipelineDependents() = 0;
    };

    /// Release pipeline-dependent state for every registered system (tick then render, including disabled ones).
    void ReleaseVulkanPipelineDependents(SystemRegistry &registry);
}
