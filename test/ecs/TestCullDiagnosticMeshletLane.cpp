#include <hgl/ecs/support/cull/CullDiagnosticMeshletLane.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    CullDiagnosticMeshletLane lane;
    if (!CullDiagnosticMeshletLaneRules::Resolve(
            3u, 4u, 18u, 72u, true, true, false, lane)
        || lane.outcome != CullDiagnosticOutcome::Passed
        || lane.instance_row != 18u
        || lane.meshlet_row != 72u)
    {
        GLogError(u8"Cull diagnostic Meshlet lane pass failed");
        return 1;
    }

    if (!CullDiagnosticMeshletLaneRules::Resolve(
            2u, 4u, 18u, 71u, true, true, true, lane)
        || lane.outcome != CullDiagnosticOutcome::NotEvaluated
        || !lane.parent_rejected)
    {
        GLogError(u8"Cull diagnostic parent rejection failed");
        return 2;
    }

    if (CullDiagnosticMeshletLaneRules::Resolve(
            1u, 4u, 18u, 70u, false, true, false, lane)
        || lane.outcome != CullDiagnosticOutcome::Invalid)
    {
        GLogError(u8"Cull diagnostic invalid lane handling failed");
        return 3;
    }

    if (!CullDiagnosticMeshletLaneRules::ValidatePayload(32u, 32u, false)
        || !CullDiagnosticMeshletLaneRules::ValidatePayload(0u, 32u, true)
        || CullDiagnosticMeshletLaneRules::ValidatePayload(33u, 32u, false)
        || CullDiagnosticMeshletLaneRules::ValidatePayload(1u, 0u, false))
    {
        GLogError(u8"Cull diagnostic Task payload capacity failed");
        return 4;
    }

    GLogInfo(u8"TestCullDiagnosticMeshletLane: all checks passed");
    return 0;
}
