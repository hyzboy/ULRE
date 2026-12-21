#include <hgl/core/ProfileResourceLedgerAdapter.h>
#include <hgl/core/ProfileMemoryMetrics.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileResourceObservability: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 4;
        policy.budget.max_values_per_frame = 128;
        policy.budget.max_pending_frames = 2;
        policy.budget.max_history_frames = 2;
        return policy;
    }

    uint64 SumMetric(const ProfileFrameRecorder &recorder, MetricID metric)
    {
        uint64 sum = 0;
        for (int i = 0; i < recorder.GetValueCount(); ++i)
            if (recorder.GetValue(i)->metric == metric &&
                recorder.GetValue(i)->status.state == SampleState::Complete)
                sum += recorder.GetValue(i)->value;
        return sum;
    }
}

int main()
{
    ProfileRegistry registry(24);
    const ResourceLedgerMetricIDs ledger_ids = RegisterResourceLedgerMetrics(registry);
    const MemoryMetricIDs memory_ids = RegisterMemoryMetrics(registry);
    registry.Freeze();
    ResourceLedgerProfileAdapter ledger;
    ResourceTelemetryLedger::Row row;
    row.kind = ResourceKind::Buffer;
    row.live = 2;
    row.peak = 3;
    row.total_acquired = 5;
    row.total_released = 3;
    row.pending_releases = 1;
    row.borrowed_slots = 2;
    row.estimated_bytes = 8192;
    ResourceTelemetryLedger::Snapshot snapshot;
    snapshot.rows.Add(row);

    ProfileFrameRecorder first;
    if (!first.BeginFrame({1, 1}, MakePolicy(), registry, 1) || !ledger.Sample({1, 1}, snapshot, 1, first, ledger_ids))
        return Check(false, "resource observation baseline starts");
    first.Seal();

    // Same physical resource reused: live stays 2, acquired/released advance by one each.
    row.live = 2;
    row.total_acquired = 6;
    row.total_released = 4;
    row.estimated_bytes = 4096;
    snapshot.rows[0] = row;
    ProfileFrameRecorder second;
    if (!second.BeginFrame({1, 2}, MakePolicy(), registry, 1) || !ledger.Sample({1, 2}, snapshot, 1, second, ledger_ids))
        return Check(false, "resource observation reuse sample starts");
    bool ok = Check(SumMetric(second, ledger_ids.acquired) == 1 &&
                    SumMetric(second, ledger_ids.released) == 1,
                    "reuse path reports one acquire/release delta without double-counting live");
    uint64 live = 0, peak = 0, bytes = 0;
    for (int i = 0; i < second.GetValueCount(); ++i)
    {
        const ProfileValue *v = second.GetValue(i);
        if (v->metric == ledger_ids.live) live = v->value;
        if (v->metric == ledger_ids.peak) peak = v->value;
        if (v->metric == ledger_ids.estimated_bytes) bytes = v->value;
    }
    ok &= Check(live == 2 && peak == 3 && bytes == 4096,
                "gauge, historical peak and owner-estimated bytes stay distinct");
    second.Seal();

    MemorySample memory;
    memory.source_generation = 1;
    memory.logical_bytes = 4096;
    memory.gpu_allocated_bytes = 8192;
    memory.pool_capacity_bytes = 16384;
    memory.observed_peak_bytes = 16384;
    memory.alloc_failures = 1;
    memory.alloc_requests = 2;
    memory.recycle_hits = 1;
    memory.sample_interval_ns = 1000000;
    memory.supported_mask = 0x1Fu;
    ProfileFrameRecorder third;
    if (!third.BeginFrame({1, 3}, MakePolicy(), registry, 1) ||
        !SampleMemoryMetrics(memory, memory_ids, third))
        return Check(false, "memory observation sample emits");
    ok &= Check(third.GetValueCount() == 9, "memory sample emits logical/GPU/peak/failure/recycle/interval fields");
    return ok ? 0 : 1;
}
