#include <hgl/render/planning/RenderStrategyTable.h>

bool CheckPlanningRenderStrategyTable()
{
    using namespace hgl::ecs;
    StrategyFacts facts{};
    const uint32_t needs = EvaluateRenderNeed(
        RenderPlanningSlotBit(RenderPlanningSlot::Geometry), facts.ToMask());
    return HasRenderNeed(needs, RenderNeed::CollectForCurrentPass)
        && HasRenderNeed(needs, RenderNeed::ShadowCaster)
        && HasRenderNeed(needs, RenderNeed::ShadowReceiver);
}
