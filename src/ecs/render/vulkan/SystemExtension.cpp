#include <hgl/ecs/render/vulkan/SystemExtension.h>

#include <hgl/ecs/core/system/System.h>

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
}
