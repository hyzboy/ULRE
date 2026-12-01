#include <hgl/ecs/support/cull/HistoryVisibilityBuffer.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    HistoryVisibilityBuffer history;
    ValueArray<CullDiagnosticIdentity> published;
    CullDiagnosticIdentity visible_a{1u, 2u, 3u, 4u, 5u, 0xFFFFFFFFu, 0u, 6u};
    CullDiagnosticIdentity visible_b{2u, 1u, 3u, 7u, 8u, 0xFFFFFFFFu, 0u, 9u};
    published.Add(visible_a);
    published.Add(visible_b);

    if (!history.Publish(7u, 10u, published, true, 0u)
        || !history.IsValid()
        || history.GetCount() != 2u)
    {
        GLogError(u8"HistoryVisibilityBuffer rejected a complete publication");
        return 1;
    }

    ValueArray<CullDiagnosticIdentity> candidates;
    candidates.Add(visible_a);
    CullDiagnosticIdentity residual = visible_b;
    residual.entity_index = 3u;
    candidates.Add(residual);

    ValueArray<CullDiagnosticIdentity> early;
    ValueArray<CullDiagnosticIdentity> remaining;
    if (!history.BuildPartition(7u, 11u, candidates, early, remaining)
        || early.GetCount() != 1
        || remaining.GetCount() != 1
        || !(early[0] == visible_a)
        || !(remaining[0] == residual))
    {
        GLogError(u8"HistoryVisibilityBuffer early/residual partition failed");
        return 2;
    }

    if (history.BuildPartition(8u, 11u, candidates, early, remaining)
        || early.GetCount() != 0
        || remaining.GetCount() != 0
        || history.GetSeedSet(7u, 12u, remaining))
    {
        GLogError(u8"HistoryVisibilityBuffer accepted an unrelated or stale frame");
        return 3;
    }

    if (!history.Publish(7u, 18u, published, true, 0u))
    {
        GLogError(u8"HistoryVisibilityBuffer ring wrap publication failed");
        return 6;
    }
    ValueArray<CullDiagnosticIdentity> wrapped_seed;
    if (!history.GetSeedSet(7u, 19u, wrapped_seed)
        || wrapped_seed.GetCount() != published.GetCount())
    {
        GLogError(u8"HistoryVisibilityBuffer ring wrap seed reuse failed");
        return 7;
    }

    ValueArray<CullDiagnosticIdentity> duplicate_candidates;
    duplicate_candidates.Add(visible_a);
    duplicate_candidates.Add(visible_a);
    if (history.BuildPartition(
            7u, 11u, duplicate_candidates, early, remaining)
        || early.GetCount() != 0
        || remaining.GetCount() != 0)
    {
        GLogError(u8"HistoryVisibilityBuffer accepted duplicate candidates");
        return 4;
    }

    if (history.Publish(7u, 11u, published, false, 0u)
        || history.IsValid()
        || history.Publish(7u, 11u, published, true, 1u)
        || history.IsValid())
    {
        GLogError(u8"HistoryVisibilityBuffer published incomplete or overflowed data");
        return 5;
    }

    GLogInfo(u8"TestHistoryVisibilityBuffer: all checks passed");
    return 0;
}
