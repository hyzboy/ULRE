#include <hgl/ecs/support/cull/CullDiagnosticPartition.h>

namespace hgl::ecs
{
    bool CullDiagnosticPartitionRules::Validate(
        const CullDiagnosticPartition &partition)
    {
        if (partition.candidate < partition.early)
            return false;
        if (partition.residual != partition.candidate - partition.early)
            return false;
        if (partition.late > partition.residual)
            return false;
        if (partition.rejected != partition.residual - partition.late)
            return false;
        if (partition.final != partition.early + partition.late)
            return false;
        return partition.IsClosed();
    }

    bool CullDiagnosticPartitionRules::ValidateCumulativeMonotonic(
        uint32_t before_count,
        uint32_t after_count)
    {
        return after_count <= before_count;
    }

    bool CullDiagnosticPartitionRules::BuildResidual(
        uint32_t candidate_count,
        uint32_t early_count,
        CullDiagnosticPartition &out_partition)
    {
        if (early_count > candidate_count)
            return false;

        out_partition = CullDiagnosticPartition{};
        out_partition.candidate = candidate_count;
        out_partition.early = early_count;
        out_partition.residual = candidate_count - early_count;
        return true;
    }
}
