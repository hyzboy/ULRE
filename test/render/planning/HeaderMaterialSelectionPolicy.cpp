#include <hgl/render/planning/MaterialSelectionPolicy.h>

bool CheckPlanningMaterialSelectionPolicy()
{
    using namespace hgl::ecs::pass_prepare;
    MaterialFallbackPolicyInputs rejected{};
    if (SelectMaterialFallbackDecision(rejected).action != MaterialFallbackAction::RejectRecipe)
        return false;

    MaterialFallbackPolicyInputs succeeded{};
    succeeded.recipe_build_succeeded = true;
    return SelectMaterialFallbackDecision(succeeded).action == MaterialFallbackAction::KeepRecipe;
}
