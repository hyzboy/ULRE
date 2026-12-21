#pragma once

#include <hgl/core/ProfileRecorder.h>

namespace hgl::profile
{
    struct MemoryMetricIDs
    {
        MetricID logical_bytes = 0;
        MetricID gpu_allocated_bytes = 0;
        MetricID private_bytes = 0;
        MetricID pool_capacity_bytes = 0;
        MetricID observed_peak_bytes = 0;
        MetricID alloc_requests = 0;
        MetricID alloc_failures = 0;
        MetricID recycle_hits = 0;
        MetricID sample_interval_ns = 0;
    };

    inline MemoryMetricIDs RegisterMemoryMetrics(ProfileRegistry &registry)
    {
        MemoryMetricIDs ids;
        ids.logical_bytes = registry.Register({"Memory.LogicalBytes", MetricKind::Gauge, MetricUnit::Bytes, MetricAggregate::Last}).id;
        ids.gpu_allocated_bytes = registry.Register({"Memory.GpuAllocatedBytes", MetricKind::Gauge, MetricUnit::Bytes, MetricAggregate::Last}).id;
        ids.private_bytes = registry.Register({"Memory.PrivateBytes", MetricKind::Gauge, MetricUnit::Bytes, MetricAggregate::Last}).id;
        ids.pool_capacity_bytes = registry.Register({"Memory.PoolCapacityBytes", MetricKind::Gauge, MetricUnit::Bytes, MetricAggregate::Last}).id;
        ids.observed_peak_bytes = registry.Register({"Memory.ObservedPeakBytes", MetricKind::Peak, MetricUnit::Bytes, MetricAggregate::Max}).id;
        ids.alloc_requests = registry.Register({"Memory.AllocRequests", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.alloc_failures = registry.Register({"Memory.AllocFailures", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.recycle_hits = registry.Register({"Memory.RecycleHits", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.sample_interval_ns = registry.Register({"Memory.SampleIntervalNs", MetricKind::Gauge, MetricUnit::Count, MetricAggregate::Last}).id;
        return ids;
    }

    enum class MemoryField : uint8 { Logical, GpuAllocated, Private, PoolCapacity, Peak, Count };

    struct MemorySample
    {
        uint64 logical_bytes = 0;
        uint64 gpu_allocated_bytes = 0;
        uint64 private_bytes = 0;
        uint64 pool_capacity_bytes = 0;
        uint64 observed_peak_bytes = 0;
        uint64 alloc_requests = 0;
        uint64 alloc_failures = 0;
        uint64 recycle_hits = 0;
        uint64 sample_interval_ns = 0;
        uint64 source_generation = 0;
        uint32 supported_mask = 0; ///< bit per MemoryField; unsupported fields are emitted as Unsupported.
    };

    struct MemoryProfileResult
    {
        MemoryField field = MemoryField::Logical;
        uint64 value = 0;
        SampleStatus status;
    };

    // Computes one frame's memory snapshot. Values are sampled/observed metrics: the peak
    // is explicitly an observed high-water mark, never claimed to be an exact instantaneous maximum.
    inline bool SampleMemoryMetrics(const MemorySample &sample, const MemoryMetricIDs &ids,
                                    ProfileFrameRecorder &recorder,
                                    MemoryProfileResult *fields = nullptr, int max_fields = 0)
    {
        if (!recorder.IsActive() || ids.logical_bytes == 0 || sample.source_generation == 0)
            return false;
        auto emit_field = [&](uint32 bit, MetricID metric, uint64 value, MemoryField field) {
            const bool supported = (sample.supported_mask & (1u << bit)) != 0;
            const SampleStatus status = supported
                ? SampleStatus{SampleState::Complete, SampleReason::None}
                : SampleStatus{SampleState::Unsupported, SampleReason::UnsupportedSource};
            SpanContext context;
            context.module_id = 3;
            context.element_type = bit;
            context.stage_id = 0;
            recorder.RecordValue(metric, supported ? value : 0, context, status);
            if (fields && max_fields > 0)
                for (int i = 0; i < max_fields; ++i)
                    if (fields[i].status.state == SampleState::Pending &&
                        fields[i].status.reason == SampleReason::None)
                    {
                        fields[i] = {field, supported ? value : 0, status};
                        break;
                    }
        };
        emit_field(static_cast<uint32>(MemoryField::Logical), ids.logical_bytes, sample.logical_bytes, MemoryField::Logical);
        emit_field(static_cast<uint32>(MemoryField::GpuAllocated), ids.gpu_allocated_bytes, sample.gpu_allocated_bytes, MemoryField::GpuAllocated);
        emit_field(static_cast<uint32>(MemoryField::Private), ids.private_bytes, sample.private_bytes, MemoryField::Private);
        emit_field(static_cast<uint32>(MemoryField::PoolCapacity), ids.pool_capacity_bytes, sample.pool_capacity_bytes, MemoryField::PoolCapacity);
        emit_field(static_cast<uint32>(MemoryField::Peak), ids.observed_peak_bytes, sample.observed_peak_bytes, MemoryField::Peak);

        SpanContext context;
        context.module_id = 3;
        const SampleStatus complete{SampleState::Complete, SampleReason::None};
        recorder.RecordValue(ids.alloc_requests, sample.alloc_requests, context, complete);
        recorder.RecordValue(ids.alloc_failures, sample.alloc_failures, context, complete);
        recorder.RecordValue(ids.recycle_hits, sample.recycle_hits, context, complete);
        if (sample.sample_interval_ns > 0)
            recorder.RecordValue(ids.sample_interval_ns, sample.sample_interval_ns, context, complete);
        return true;
    }
}
