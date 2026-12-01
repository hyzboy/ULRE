#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <cstdint>

namespace hgl::ecs
{
    struct CullDiagnosticPartition
    {
        uint32_t candidate = 0;
        uint32_t early = 0;
        uint32_t residual = 0;
        uint32_t late = 0;
        uint32_t rejected = 0;
        uint32_t final = 0;

        bool IsClosed() const
        {
            return early + residual == candidate
                && late + rejected == residual
                && early + late == final;
        }
    };

    class CullDiagnosticPartitionRules
    {
    public:
        static bool Validate(const CullDiagnosticPartition &partition);
        static bool ValidateCumulativeMonotonic(
            uint32_t before_count,
            uint32_t after_count);
        static bool BuildResidual(
            uint32_t candidate_count,
            uint32_t early_count,
            CullDiagnosticPartition &out_partition);
    };
}
