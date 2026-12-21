#include <hgl/core/ProfileResourceLedgerAdapter.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileResourceLedger: %s", what);
        return ok;
    }

    ResourceTelemetryLedger::Row MakeRow(uint32 live, uint64 acquired, uint64 released)
    {
        ResourceTelemetryLedger::Row row;
        row.kind = ResourceKind::Geometry;
        row.live = live;
        row.peak = live + 5;
        row.total_acquired = acquired;
        row.total_released = released;
        row.stale_resolve = acquired;
        row.generation_wrap = 0;
        row.pending_releases = 2;
        row.borrowed_slots = 1;
        row.estimated_bytes = 1024;
        return row;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 4;
        policy.budget.max_values_per_frame = 64;
        policy.budget.max_pending_frames = 1;
        policy.budget.max_history_frames = 1;
        return policy;
    }
}

int main()
{
    ProfileRegistry registry(12);
    const ResourceLedgerMetricIDs ids = RegisterResourceLedgerMetrics(registry);
    registry.Freeze();
    ResourceLedgerProfileAdapter adapter;
    ResourceTelemetryLedger::Snapshot snapshot;
    snapshot.rows.Add(MakeRow(7, 10, 3));
    ResourceTelemetryLedger::Snapshot next;
    next.rows.Add(MakeRow(9, 15, 6));

    ProfileFrameRecorder recorder;
    bool ok = Check(recorder.BeginFrame({1, 1}, MakePolicy(), registry, 1), "ledger frame begins");
    ok &= Check(adapter.Sample({1, 1}, snapshot, 1, recorder, ids), "first sample primes the source");
    int complete_values = 0;
    for (int i = 0; i < recorder.GetValueCount(); ++i)
        if (recorder.GetValue(i)->status.state == SampleState::Complete)
            ++complete_values;
    ok &= Check(recorder.GetValueCount() == 9 && complete_values == 9,
                "each ledger row emits acquired/released/stale/wrap/live/peak/pending/borrowed/bytes");
    recorder.Seal();

    ProfileFrameRecorder second;
    if (!second.BeginFrame({1, 2}, MakePolicy(), registry, 1))
        return Check(false, "second ledger frame begins");
    ok &= Check(adapter.Sample({1, 2}, next, 1, second, ids), "same generation sample succeeds");
    uint64 acquired = 0, released = 0;
    for (int i = 0; i < second.GetValueCount(); ++i)
    {
        if (second.GetValue(i)->metric == ids.acquired)
            acquired = second.GetValue(i)->value;
        if (second.GetValue(i)->metric == ids.released)
            released = second.GetValue(i)->value;
    }
    ok &= Check(acquired == 5 && released == 3, "cumulative counters are differenced within one generation");
    second.Seal();

    ProfileFrameRecorder reset_frame;
    if (!reset_frame.BeginFrame({1, 3}, MakePolicy(), registry, 1))
        return Check(false, "reset frame begins");
    ok &= Check(!adapter.Sample({1, 3}, snapshot, 2, reset_frame, ids),
                "new source generation explicitly invalidates cumulative deltas");
    bool saw_reset = false;
    for (int i = 0; i < reset_frame.GetValueCount(); ++i)
        if (reset_frame.GetValue(i)->status.state == SampleState::Dropped &&
            reset_frame.GetValue(i)->status.reason == SampleReason::Reset)
            saw_reset = true;
    ok &= Check(saw_reset, "reset samples carry reason Reset instead of numeric zero as valid");
    return ok ? 0 : 1;
}
