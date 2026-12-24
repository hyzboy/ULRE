#include <hgl/render/planning/MaterialSelectionFacts.h>

bool CheckPlanningMaterialSelectionFacts()
{
    hgl::ecs::pass_prepare::MaterialSelectionFactInputs inputs{};
    inputs.entity_id = hgl::EntityID(7u, 1u);
    inputs.pass_route = hgl::ecs::RenderPassRoute::Color;
    const auto facts = hgl::ecs::pass_prepare::ProjectMaterialSelectionFacts(inputs);
    return facts.entity_id == inputs.entity_id && facts.pass_index == hgl::ecs::RenderPassSlot::Main;
}
