#include <hgl/ecs/support/cull/CullDiagnosticPartition.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    CullDiagnosticPartition partition;
    if (!CullDiagnosticPartitionRules::BuildResidual(100u, 30u, partition)
        || partition.candidate != 100u
        || partition.early != 30u
        || partition.residual != 70u)
    {
        GLogError(u8"Cull diagnostic residual partition failed");
        return 1;
    }

    partition.late = 60u;
    partition.rejected = 10u;
    partition.final = 90u;
    if (!CullDiagnosticPartitionRules::Validate(partition))
    {
        GLogError(u8"Cull diagnostic closed partition failed");
        return 2;
    }

    partition.rejected = 11u;
    if (CullDiagnosticPartitionRules::Validate(partition))
    {
        GLogError(u8"Cull diagnostic leaked partition was accepted");
        return 3;
    }

    if (!CullDiagnosticPartitionRules::ValidateCumulativeMonotonic(100u, 70u)
        || CullDiagnosticPartitionRules::ValidateCumulativeMonotonic(70u, 71u))
    {
        GLogError(u8"Cull diagnostic cumulative monotonicity failed");
        return 4;
    }

    CullDiagnosticPartition overflow;
    if (CullDiagnosticPartitionRules::BuildResidual(20u, 21u, overflow)
        || overflow.candidate != 0u)
    {
        GLogError(u8"Cull diagnostic residual overflow guard failed");
        return 5;
    }

    GLogInfo(u8"TestCullDiagnosticPartition: all checks passed");
    return 0;
}
