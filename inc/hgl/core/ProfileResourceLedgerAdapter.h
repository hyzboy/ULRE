#pragma once

#include <hgl/core/ProfileRecorder.h>
#include <hgl/core/ResourceTelemetryLedger.h>

namespace hgl::profile
{
    struct ResourceLedgerMetricIDs
    {
        MetricID acquired = 0;
        MetricID released = 0;
        MetricID stale_resolve = 0;
        MetricID generation_wrap = 0;
        MetricID live = 0;
        MetricID peak = 0;
        MetricID pending_releases = 0;
        MetricID borrowed_slots = 0;
        MetricID estimated_bytes = 0;
    };

    inline ResourceLedgerMetricIDs RegisterResourceLedgerMetrics(ProfileRegistry &registry)
    {
        ResourceLedgerMetricIDs ids;
        ids.acquired = registry.Register({"Resource.Acquired", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.released = registry.Register({"Resource.Released", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.stale_resolve = registry.Register({"Resource.StaleResolve", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.generation_wrap = registry.Register({"Resource.GenerationWrap", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.live = registry.Register({"Resource.Live", MetricKind::Gauge, MetricUnit::Count, MetricAggregate::Last}).id;
        ids.peak = registry.Register({"Resource.Peak", MetricKind::Peak, MetricUnit::Count, MetricAggregate::Max}).id;
        ids.pending_releases = registry.Register({"Resource.PendingReleases", MetricKind::Gauge, MetricUnit::Count, MetricAggregate::Last}).id;
        ids.borrowed_slots = registry.Register({"Resource.BorrowedSlots", MetricKind::Gauge, MetricUnit::Count, MetricAggregate::Last}).id;
        ids.estimated_bytes = registry.Register({"Resource.EstimatedBytes", MetricKind::Gauge, MetricUnit::Bytes, MetricAggregate::Last}).id;
        return ids;
    }

    // Owner-thread adapter. It reads a self-consistent ledger snapshot and never mutates or
    // retains ledger resources. Cumulative counters are differenced within one source generation.
    class ResourceLedgerProfileAdapter
    {
        struct Baseline
        {
            uint64 total_acquired = 0;
            uint64 total_released = 0;
            uint64 stale_resolve = 0;
            uint64 generation_wrap = 0;
            bool valid = false;
        };

        static constexpr uint32 kMaxKinds = static_cast<uint32>(ResourceKind::Count);
        Baseline baselines[kMaxKinds];
        uint64 last_generation = 0;
        bool primed = false;

    public:
        bool Prime(const ResourceTelemetryLedger::Snapshot &snapshot, uint64 generation)
        {
            if (generation == 0)
                return false;
            for (uint32 i = 0; i < kMaxKinds; ++i)
                baselines[i] = {};
            for (int i = 0; i < snapshot.rows.GetCount(); ++i)
            {
                const ResourceTelemetryLedger::Row &row = snapshot.rows[i];
                const uint32 kind = static_cast<uint32>(row.kind);
                if (kind == 0 || kind >= kMaxKinds)
                    continue;
                baselines[kind] = {row.total_acquired, row.total_released,
                                   row.stale_resolve, row.generation_wrap, true};
            }
            last_generation = generation;
            primed = true;
            return true;
        }

        // Emits into the caller's active recorder. A first sample or a source generation/reset
        // discontinuity emits explicit dropped/reset samples instead of fabricating deltas.
        bool Sample(const FrameKey &frame, const ResourceTelemetryLedger::Snapshot &snapshot,
                    uint64 generation, ProfileFrameRecorder &recorder, const ResourceLedgerMetricIDs &ids)
        {
            (void)frame;
            if (!recorder.IsActive() || generation == 0 || ids.live == 0)
                return false;
            const bool reset = primed && (generation != last_generation);
            if (!primed || reset)
                Prime(snapshot, generation);
            if (reset)
            {
                for (uint32 kind = 1; kind < kMaxKinds; ++kind)
                {
                    SpanContext context;
                    context.module_id = 1;
                    context.element_type = kind;
                    context.element_instance = kind;
                    recorder.RecordValue(ids.live, 0, context, {SampleState::Dropped, SampleReason::Reset});
                }
            }

            bool all_ok = true;
            for (int i = 0; i < snapshot.rows.GetCount(); ++i)
            {
                const ResourceTelemetryLedger::Row &row = snapshot.rows[i];
                const uint32 kind = static_cast<uint32>(row.kind);
                if (kind == 0 || kind >= kMaxKinds)
                    continue;
                Baseline &base = baselines[kind];
                if (!base.valid)
                {
                    base = {row.total_acquired, row.total_released,
                            row.stale_resolve, row.generation_wrap, true};
                }
                SpanContext context;
                context.module_id = 1;
                context.element_type = kind;
                context.element_instance = kind;
                const bool regressed = reset || row.total_acquired < base.total_acquired ||
                                       row.total_released < base.total_released ||
                                       row.stale_resolve < base.stale_resolve ||
                                       row.generation_wrap < base.generation_wrap;
                const SampleStatus status = regressed
                    ? SampleStatus{SampleState::Dropped, SampleReason::Reset}
                    : SampleStatus{SampleState::Complete, SampleReason::None};
                if (regressed)
                    all_ok = false;
                recorder.RecordValue(ids.acquired,
                    regressed ? 0 : row.total_acquired - base.total_acquired, context, status);
                recorder.RecordValue(ids.released,
                    regressed ? 0 : row.total_released - base.total_released, context, status);
                recorder.RecordValue(ids.stale_resolve,
                    regressed ? 0 : row.stale_resolve - base.stale_resolve, context, status);
                recorder.RecordValue(ids.generation_wrap,
                    regressed ? 0 : row.generation_wrap - base.generation_wrap, context, status);
                recorder.RecordValue(ids.live, row.live, context, status);
                recorder.RecordValue(ids.peak, row.peak, context, status);
                recorder.RecordValue(ids.pending_releases, row.pending_releases, context, status);
                recorder.RecordValue(ids.borrowed_slots, row.borrowed_slots, context, status);
                recorder.RecordValue(ids.estimated_bytes, row.estimated_bytes, context, status);
                base = {row.total_acquired, row.total_released,
                        row.stale_resolve, row.generation_wrap, true};
            }
            return all_ok;
        }
    };
}
