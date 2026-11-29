#include <hgl/ecs/support/cull/CullDiagnosticComparator.h>

namespace hgl::ecs
{
    bool CullDiagnosticComparator::CompareVisibleToRejected(
        const hgl::ValueArray<CullDiagnosticIdentity> &baseline_visible,
        const hgl::ValueArray<CullDiagnosticIdentity> &rejected,
        hgl::ValueArray<CullDiagnosticIdentity> &out_misculled)
    {
        out_misculled.Clear();

        for (int r = 0; r < rejected.GetCount(); ++r)
        {
            const CullDiagnosticIdentity &rejected_identity =
                rejected[r];
            if (!rejected_identity.IsValid())
                continue;

            for (int b = 0; b < baseline_visible.GetCount(); ++b)
            {
                if (baseline_visible[b] == rejected_identity)
                {
                    out_misculled.Add(rejected_identity);
                    break;
                }
            }
        }

        return out_misculled.GetCount() == 0;
    }

    bool CullDiagnosticComparator::ValidateFaultInjected(
        CullDiagnosticFault fault,
        bool injector_applied,
        bool evidence_detected)
    {
        if (!IsKnownFault(fault))
            return false;
        return injector_applied && evidence_detected;
    }

    bool CullDiagnosticComparator::IsKnownFault(
        CullDiagnosticFault fault)
    {
        switch (fault)
        {
        case CullDiagnosticFault::ZeroHZB:
        case CullDiagnosticFault::StaleHZB:
        case CullDiagnosticFault::WrongZComparison:
        case CullDiagnosticFault::MissingOddMipEdge:
        case CullDiagnosticFault::WrongWorldTransform:
        case CullDiagnosticFault::WrongIdentityMapping:
            return true;
        }
        return false;
    }

    bool CullDiagnosticComparator::ValidateClosure(
        uint32_t candidate_count,
        uint32_t passed_count,
        uint32_t rejected_count,
        uint32_t not_evaluated_count)
    {
        if (candidate_count != passed_count + rejected_count + not_evaluated_count)
            return false;
        return true;
    }
}
