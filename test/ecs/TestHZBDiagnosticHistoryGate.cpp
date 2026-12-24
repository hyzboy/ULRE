#include <hgl/ecs/support/cull/HZBDiagnosticHistoryGate.h>
#include <hgl/ecs/support/cull/HZBProductionEvidenceBaseline.generated.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    HZBDiagnosticHistoryGate gate;
    if (gate.HasHistory()
        || gate.IsValidFor(1u, 1u))
    {
        GLogError(u8"HZB diagnostic history gate accepted empty history");
        return 1;
    }

    if (!gate.MarkGPUComplete(1u, 10u))
    {
        GLogError(u8"HZB diagnostic GPU completion mark failed");
        return 2;
    }
    if (!gate.Publish(1u, 10u, 100u, 30u, 70u, 60u, 10u, 90u))
    {
        GLogError(u8"HZB diagnostic history publication failed");
        return 3;
    }
    if (!gate.IsValidFor(1u, 11u))
    {
        GLogError(u8"HZB diagnostic next-frame history rejected");
        return 4;
    }
    if (gate.IsValidFor(1u, 12u)
        || gate.IsValidFor(2u, 11u)
        || gate.IsValidFor(1u, 10u))
    {
        GLogError(u8"HZB diagnostic stale/world/old history accepted");
        return 5;
    }

    if (gate.Publish(1u, 11u, 100u, 30u, 70u, 60u, 10u, 90u))
    {
        GLogError(u8"HZB diagnostic unpublished GPU frame was published");
        return 6;
    }

    if (!gate.MarkGPUComplete(1u, 11u)
        || gate.Publish(1u, 11u, 100u, 30u, 70u, 61u, 10u, 91u))
    {
        GLogError(u8"HZB diagnostic closed partition leak was published");
        return 7;
    }

    gate.Invalidate();
    if (!gate.MarkGPUComplete(1u, 12u)
        || !gate.PublishFinal(1u, 12u, 100u, 30u, 70u, 60u, 10u, 90u)
        || !gate.IsValidFor(1u, 13u))
    {
        GLogError(u8"HZB diagnostic closed final publication failed");
        return 12;
    }
    if (gate.PublishFinal(1u, 12u, 100u, 30u, 70u, 60u, 11u, 90u))
    {
        GLogError(u8"HZB diagnostic final publication accepted a leak");
        return 13;
    }

    gate.Invalidate();
    if (gate.HasHistory()
        || gate.IsValidFor(1u, 12u))
    {
        GLogError(u8"HZB diagnostic invalidation failed");
        return 8;
    }

    HZBProductionEvidence evidence;
    if (gate.IsProductionEnableAllowed())
    {
        GLogError(u8"HZB production gate accepted empty evidence");
        return 9;
    }
    evidence.hzb_mip_match = true;
    evidence.reference_identity_match = true;
    evidence.zero_misculled = true;
    evidence.dynamic_recovery_valid = true;
    if (gate.IsProductionEnableAllowed())
    {
        GLogError(u8"HZB production gate accepted incomplete evidence");
        return 10;
    }
    evidence.performance_gain_valid = true;
    gate.SetProductionEvidence(evidence);
    if (!gate.IsProductionEnableAllowed()
        || !gate.GetProductionEvidence().IsComplete())
    {
        GLogError(u8"HZB production gate rejected complete evidence");
        return 11;
    }

    // C3：默认模式选择 = 证据完整性 + 生成基线（当前全 false）双重门禁。
    if (IsTwoPhaseDefaultAllowed(HZBProductionEvidence{})
        || IsTwoPhaseDefaultAllowed(hgl::ecs::generated::kMeasuredEvidence))
    {
        GLogError(u8"HZB default mode gate accepted incomplete evidence");
        return 12;
    }
    if (!IsTwoPhaseDefaultAllowed(evidence))
    {
        GLogError(u8"HZB default mode gate rejected complete evidence");
        return 13;
    }
    if (hgl::ecs::generated::kMeasuredEvidence.IsComplete())
    {
        GLogError(u8"HZB measured-evidence baseline claims unproven PASS");
        return 14;
    }

    GLogInfo(u8"TestHZBDiagnosticHistoryGate: all checks passed");
    return 0;
}
