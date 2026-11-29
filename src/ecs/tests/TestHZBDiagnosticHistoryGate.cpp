#include <hgl/ecs/support/cull/HZBDiagnosticHistoryGate.h>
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
    if (gate.HasHistory()
        || gate.IsValidFor(1u, 12u))
    {
        GLogError(u8"HZB diagnostic invalidation failed");
        return 8;
    }

    GLogInfo(u8"TestHZBDiagnosticHistoryGate: all checks passed");
    return 0;
}
