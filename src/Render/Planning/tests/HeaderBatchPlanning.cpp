#include <hgl/render/planning/BatchPlanning.h>

bool CheckPlanningBatchPlanning()
{
    const auto plan = hgl::ecs::pass_prepare::PlanBatchRangeWithLookup(
        0u, 2u, [](uint32_t i) { return i == 0u ? 3u : 5u; },
        0u, 0u, 16u, 8u, hgl::ecs::pass_prepare::kBatchSliceRowAlignment);
    return plan.accepted && plan.bucket_count == 2u && plan.inst_rows == 12u && plan.next_batch_index == 2u;
}
