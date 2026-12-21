#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/system/System.h>
namespace hgl::ecs
{
    void ECSContext::SetSystemGroupEnabled(SystemGroupKey group, bool enabled)
    {
        system_registry.SetGroupEnabled(group, enabled);
    }

}
