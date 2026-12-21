#include <hgl/ecs/render/vulkan/SystemExtension.h>

#include <hgl/ecs/core/system/System.h>
#include <hgl/ecs/core/system/SystemRegistry.h>

namespace hgl::ecs
{
    bool InvokeVulkanRenderCommand(System *system,
                                   ::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                   const float deltaTime)
    {
        auto *capability = dynamic_cast<IVulkanRenderCommandSystem *>(system);
        if (!capability)
            return false;

        capability->RenderCommand(cmd, deltaTime);
        return true;
    }

    void ReleaseVulkanPipelineDependents(SystemRegistry &registry)
    {
        registry.ForEachRegisteredSystem([](System *system)
        {
            auto *capability = dynamic_cast<IVulkanPipelineDependentSystem *>(system);
            if (capability)
                capability->ReleasePipelineDependents();
        });
    }
}
