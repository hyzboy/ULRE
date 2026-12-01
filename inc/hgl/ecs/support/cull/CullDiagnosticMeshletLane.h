#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <cstdint>

namespace hgl::ecs
{
    struct CullDiagnosticMeshletLane
    {
        uint32_t lane = 0;
        uint32_t workgroup_x = 0;
        uint32_t instance_row = 0;
        uint32_t meshlet_row = 0;
        bool item_valid = false;
        bool meshlet_valid = false;
        bool parent_rejected = false;
        CullDiagnosticOutcome outcome =
            CullDiagnosticOutcome::NotEvaluated;
    };

    class CullDiagnosticMeshletLaneRules
    {
    public:
        static bool Resolve(uint32_t lane,
                            uint32_t workgroup_x,
                            uint32_t instance_row,
                            uint32_t meshlet_row,
                            bool item_valid,
                            bool meshlet_valid,
                            bool parent_rejected,
                            CullDiagnosticMeshletLane &out_lane);
        static bool ValidatePayload(
            uint32_t survivor_count,
            uint32_t max_survivors,
            bool parent_rejected_present);
    };
}
