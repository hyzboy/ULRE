#include <hgl/ecs/render/SystemGroupPolicy.h>

namespace hgl::ecs
{
    void RegisterRenderSystemGroups(SystemRegistry &registry)
    {
        for (uint32_t g = 1; g < kSystemGroupCount; ++g)
        {
            const SystemGroupID group = static_cast<SystemGroupID>(g);
            registry.BindElementTypeToSystemGroup(AnsiString(kSystemGroupNames[g]), ToSystemGroupKey(group));
        }
    }
}
