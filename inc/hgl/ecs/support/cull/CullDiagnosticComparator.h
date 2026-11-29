#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    enum class CullDiagnosticFault : uint8_t
    {
        ZeroHZB,
        StaleHZB,
        WrongZComparison,
        MissingOddMipEdge,
        WrongWorldTransform,
        WrongIdentityMapping
    };

    class CullDiagnosticComparator
    {
    public:
        static bool CompareVisibleToRejected(
            const hgl::ValueArray<CullDiagnosticIdentity> &baseline_visible,
            const hgl::ValueArray<CullDiagnosticIdentity> &rejected,
            hgl::ValueArray<CullDiagnosticIdentity> &out_misculled);

        static bool ValidateFaultInjected(
            CullDiagnosticFault fault,
            bool injector_applied,
            bool evidence_detected);

        static bool IsKnownFault(CullDiagnosticFault fault);
        static bool ValidateClosure(
            uint32_t candidate_count,
            uint32_t passed_count,
            uint32_t rejected_count,
            uint32_t not_evaluated_count);
    };
}
