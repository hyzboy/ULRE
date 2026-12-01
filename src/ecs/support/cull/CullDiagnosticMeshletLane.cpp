#include <hgl/ecs/support/cull/CullDiagnosticMeshletLane.h>

namespace hgl::ecs
{
    bool CullDiagnosticMeshletLaneRules::Resolve(
        uint32_t lane,
        uint32_t workgroup_x,
        uint32_t instance_row,
        uint32_t meshlet_row,
        bool item_valid,
        bool meshlet_valid,
        bool parent_rejected,
        CullDiagnosticMeshletLane &out_lane)
    {
        out_lane = CullDiagnosticMeshletLane{};
        out_lane.lane = lane;
        out_lane.workgroup_x = workgroup_x;
        out_lane.instance_row = instance_row;
        out_lane.meshlet_row = meshlet_row;
        out_lane.item_valid = item_valid;
        out_lane.meshlet_valid = meshlet_valid;
        out_lane.parent_rejected = parent_rejected;

        if (!item_valid || !meshlet_valid)
        {
            out_lane.outcome = CullDiagnosticOutcome::Invalid;
            return false;
        }
        if (parent_rejected)
        {
            out_lane.outcome = CullDiagnosticOutcome::NotEvaluated;
            return true;
        }

        out_lane.outcome = CullDiagnosticOutcome::Passed;
        return true;
    }

    bool CullDiagnosticMeshletLaneRules::ValidatePayload(
        uint32_t survivor_count,
        uint32_t max_survivors,
        bool parent_rejected_present)
    {
        if (max_survivors == 0u)
            return false;
        if (survivor_count > max_survivors)
            return false;
        if (parent_rejected_present && survivor_count == 0u)
            return true;
        return true;
    }
}
