#pragma once

#include <hgl/core/ProfileRecorder.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>

namespace hgl::profile
{
    struct ResourceUseMetricIDs
    {
        MetricID active = 0, acquired = 0, rejected = 0, blocked = 0, released = 0;
        MetricID unproven = 0, deps = 0, peak = 0, submits_live = 0, submits_bound = 0;
        MetricID requests = 0, reuse = 0, rollbacks = 0, index_calls = 0, index_failed = 0;
    };

    inline ResourceUseMetricIDs RegisterResourceUseMetrics(ProfileRegistry &registry)
    {
        ResourceUseMetricIDs ids;
        ids.active = registry.Register({"Use.Active", MetricKind::Gauge, MetricUnit::Count, MetricAggregate::Last}).id;
        ids.acquired = registry.Register({"Use.Acquired", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.rejected = registry.Register({"Use.Rejected", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.blocked = registry.Register({"Use.Blocked", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.released = registry.Register({"Use.Released", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.unproven = registry.Register({"Use.Unproven", MetricKind::Gauge, MetricUnit::Count, MetricAggregate::Last}).id;
        ids.deps = registry.Register({"Use.DepsRecorded", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.peak = registry.Register({"Use.PeakActive", MetricKind::Peak, MetricUnit::Count, MetricAggregate::Max}).id;
        ids.submits_live = registry.Register({"Use.SubmitsLive", MetricKind::Gauge, MetricUnit::Count, MetricAggregate::Last}).id;
        ids.submits_bound = registry.Register({"Use.SubmitsBound", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.requests = registry.Register({"Use.Requests", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.reuse = registry.Register({"Use.Reuse", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.rollbacks = registry.Register({"Use.Rollbacks", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.index_calls = registry.Register({"Use.IndexCalls", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ids.index_failed = registry.Register({"Use.IndexFailed", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        return ids;
    }

    // Owner-thread adapter over ::hgl::render::vulkan::ResourceUseSetReport. New Open generations and regressed
    // counters explicitly invalidate deltas; reads never query or mutate the use set.
    class ResourceUseProfileAdapter
    {
        struct Base
        {
            uint64 owner = 0;
            uint32 generation = 0;
            uint32 acquired = 0, rejected = 0, blocked = 0, released = 0, deps = 0;
            uint32 bound = 0, requests = 0, reuse = 0, rollbacks = 0, calls = 0, failed = 0;
            bool valid = false;
        } base;

        static bool Regressed(const Base &b, const ::hgl::render::vulkan::ResourceUseSetReport &r)
        {
            return r.uses_acquired < b.acquired || r.uses_rejected < b.rejected ||
                   r.uses_blocked < b.blocked || r.uses_released < b.released ||
                   r.deps_recorded < b.deps || r.submits_bound < b.bound ||
                   r.requests < b.requests || r.hold_reused < b.reuse ||
                   r.rollbacks < b.rollbacks || r.index_register_calls < b.calls ||
                   r.index_register_failed < b.failed;
        }

        static Base Capture(const ::hgl::render::vulkan::ResourceUseSetReport &r)
        {
            Base b;
            b.owner = r.owner_id;
            b.generation = r.owner_generation;
            b.acquired = r.uses_acquired; b.rejected = r.uses_rejected;
            b.blocked = r.uses_blocked; b.released = r.uses_released;
            b.deps = r.deps_recorded; b.bound = r.submits_bound;
            b.requests = r.requests; b.reuse = r.hold_reused; b.rollbacks = r.rollbacks;
            b.calls = r.index_register_calls; b.failed = r.index_register_failed;
            b.valid = true;
            return b;
        }

    public:
        bool Sample(const ::hgl::render::vulkan::ResourceUseSetReport &report, ProfileFrameRecorder &recorder,
                    const ResourceUseMetricIDs &ids)
        {
            if (!recorder.IsActive() || ids.active == 0)
                return false;
            const bool generation_changed = base.valid &&
                (report.owner_id != base.owner || report.owner_generation != base.generation);
            const bool reset = generation_changed || (base.valid && Regressed(base, report));
            if (!base.valid || generation_changed || reset)
                base = Capture(report);
            const SampleStatus status = reset
                ? SampleStatus{SampleState::Dropped, SampleReason::Reset}
                : SampleStatus{SampleState::Complete, SampleReason::None};
            SpanContext context;
            context.module_id = 2;
            context.element_type = 0;
            context.stage_id = 1;
            recorder.RecordValue(ids.active, report.uses_active, context, status);
            recorder.RecordValue(ids.unproven, report.uses_unproven, context, status);
            recorder.RecordValue(ids.peak, report.peak_active, context, status);
            recorder.RecordValue(ids.submits_live, report.submits_live, context, status);
            if (reset)
            {
                recorder.RecordValue(ids.acquired, 0, context, status);
                recorder.RecordValue(ids.rejected, 0, context, status);
                recorder.RecordValue(ids.blocked, 0, context, status);
                recorder.RecordValue(ids.released, 0, context, status);
                recorder.RecordValue(ids.deps, 0, context, status);
                recorder.RecordValue(ids.submits_bound, 0, context, status);
                recorder.RecordValue(ids.requests, 0, context, status);
                recorder.RecordValue(ids.reuse, 0, context, status);
                recorder.RecordValue(ids.rollbacks, 0, context, status);
                recorder.RecordValue(ids.index_calls, 0, context, status);
                recorder.RecordValue(ids.index_failed, 0, context, status);
                return false;
            }
            recorder.RecordValue(ids.acquired, report.uses_acquired - base.acquired, context, status);
            recorder.RecordValue(ids.rejected, report.uses_rejected - base.rejected, context, status);
            recorder.RecordValue(ids.blocked, report.uses_blocked - base.blocked, context, status);
            recorder.RecordValue(ids.released, report.uses_released - base.released, context, status);
            recorder.RecordValue(ids.deps, report.deps_recorded - base.deps, context, status);
            recorder.RecordValue(ids.submits_bound, report.submits_bound - base.bound, context, status);
            recorder.RecordValue(ids.requests, report.requests - base.requests, context, status);
            recorder.RecordValue(ids.reuse, report.hold_reused - base.reuse, context, status);
            recorder.RecordValue(ids.rollbacks, report.rollbacks - base.rollbacks, context, status);
            recorder.RecordValue(ids.index_calls, report.index_register_calls - base.calls, context, status);
            recorder.RecordValue(ids.index_failed, report.index_register_failed - base.failed, context, status);
            base = Capture(report);
            return true;
        }
    };
}
