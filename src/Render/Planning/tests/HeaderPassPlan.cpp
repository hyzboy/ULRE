#include <hgl/render/planning/PassPlan.h>

bool CheckPlanningPassPlan()
{
    using namespace hgl::render::planning;
    const RenderPassPlan plan = BuildFixedRenderPassPlan();
    return plan.slices.GetCount() == 5
        && plan.slices[0].start_phase == kPhaseRenderDrawSubmit
        && plan.slices[4].end_phase == kPhaseRenderStat;
}
