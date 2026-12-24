#include <hgl/render/planning/RenderPassSlot.h>

bool CheckPlanningRenderPassSlot()
{
    return hgl::ecs::RenderPassSlot::Main == 0u
        && hgl::ecs::RenderPassSlot::Shadow == 1u
        && hgl::ecs::RenderPassSlot::Count == 2u;
}
