#include <hgl/ecs/support/cull/CullDiagnosticComparator.h>
#include <hgl/log/Log.h>
#include <hgl/type/ValueArray.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    CullDiagnosticIdentity visible_a{
        1u, 1u, 1u, 3u, 12u, 1u, 2u, 20u
    };
    CullDiagnosticIdentity visible_b{
        2u, 1u, 1u, 4u, 13u, 1u, 2u, 20u
    };
    CullDiagnosticIdentity rejected{
        1u, 1u, 1u, 3u, 12u, 1u, 2u, 20u
    };
    rejected.instance_row = 99u;
    rejected.bucket_slot = 101u;

    ValueArray<CullDiagnosticIdentity> baseline;
    baseline.Add(visible_a);
    baseline.Add(visible_b);
    ValueArray<CullDiagnosticIdentity> reject;
    reject.Add(rejected);
    ValueArray<CullDiagnosticIdentity> misculled;

    if (CullDiagnosticComparator::CompareVisibleToRejected(
            baseline, reject, misculled)
        || misculled.GetCount() != 1
        || misculled[0] != visible_a)
    {
        GLogError(u8"Cull diagnostic mis-cull comparator failed");
        return 1;
    }

    ValueArray<CullDiagnosticIdentity> safe_reject;
    CullDiagnosticIdentity not_visible{
        9u, 1u, 1u, 8u, 80u, 1u, 2u, 20u
    };
    safe_reject.Add(not_visible);
    misculled.Clear();
    if (!CullDiagnosticComparator::CompareVisibleToRejected(
            baseline, safe_reject, misculled)
        || misculled.GetCount() != 0)
    {
        GLogError(u8"Cull diagnostic valid rejection comparator failed");
        return 2;
    }

    const CullDiagnosticFault faults[] = {
        CullDiagnosticFault::ZeroHZB,
        CullDiagnosticFault::StaleHZB,
        CullDiagnosticFault::WrongZComparison,
        CullDiagnosticFault::MissingOddMipEdge,
        CullDiagnosticFault::WrongWorldTransform,
        CullDiagnosticFault::WrongIdentityMapping
    };
    for (uint32_t i = 0u;
         i < static_cast<uint32_t>(6u);
         ++i)
    {
        if (!CullDiagnosticComparator::ValidateFaultInjected(
                faults[i], true, true))
        {
            GLogError(u8"Cull diagnostic known fault validation failed: %u", i);
            return 3;
        }
        if (CullDiagnosticComparator::ValidateFaultInjected(
                faults[i], true, false))
        {
            GLogError(u8"Cull diagnostic undetected fault accepted: %u", i);
            return 4;
        }
    }

    if (!CullDiagnosticComparator::ValidateClosure(100u, 70u, 20u, 10u)
        || CullDiagnosticComparator::ValidateClosure(100u, 70u, 20u, 11u))
    {
        GLogError(u8"Cull diagnostic closure validation failed");
        return 5;
    }

    GLogInfo(u8"TestCullDiagnosticComparator: all checks passed");
    return 0;
}
