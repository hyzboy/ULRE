#include <hgl/core/ProfileMerge.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;
using hgl::uint64;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileMerge: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.filter.module_mask = 0xFFFFFFFFu;
        policy.filter.element_mask = 0xFFFFFFFFu;
        policy.filter.stage_mask = 0xFFFFFFFFu;
        policy.filter.frame_begin = 1;
        policy.filter.frame_end = 10;
        policy.budget.max_cpu_spans_per_frame = 8;
        policy.budget.max_values_per_frame = 8;
        policy.budget.max_pending_frames = 2;
        policy.budget.max_history_frames = 2;
        return policy;
    }

    bool TestLaneMerge()
    {
        ProfileRegistry registry(8);
        const MetricID duration = registry.Register({"Merge.Root", MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        const MetricID total = registry.Register({"Merge.Total", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        const MetricID last = registry.Register({"Merge.Last", MetricKind::Gauge, MetricUnit::Bytes, MetricAggregate::Last}).id;
        const MetricID peak = registry.Register({"Merge.Peak", MetricKind::Peak, MetricUnit::Bytes, MetricAggregate::Max}).id;
        registry.Freeze();
        const ProfilePolicy policy = MakePolicy();
        const FrameKey key{1, 2};
        ProfileFrameRecorder lane_a, lane_b;
        if (!lane_a.BeginFrame(key, policy, registry, 5) || !lane_b.BeginFrame(key, policy, registry, 7))
            return Check(false, "both lanes begin");
        SpanContext context;
        context.module_id = 1;
        const SpanHandle root_a = lane_a.BeginSpan(duration, context, 10);
        SpanContext child_context = context;
        child_context.parent = root_a.id;
        lane_a.EndSpan(lane_a.BeginSpan(duration, child_context, 12), 15);
        lane_a.EndSpan(root_a, 20);
        const SpanHandle root_b = lane_b.BeginSpan(duration, context, 30);
        lane_b.EndSpan(root_b, 40);

        lane_a.RecordValue(total, 10, context);
        lane_a.RecordValue(last, 20, context);
        lane_a.RecordValue(peak, 8, context);
        lane_b.RecordValue(total, 15, context);
        lane_b.RecordValue(last, 30, context);
        lane_b.RecordValue(peak, 11, context);
        lane_a.Seal();
        lane_b.Seal();

        const ProfileFrameRecorder *lanes[] = {&lane_a, &lane_b};
        ProfileMergedFrame merged;
        bool ok = Check(MergeProfileLanes(registry, lanes, 2, merged, 8, 8),
                        "sealed matching lanes merge");
        const ProfileAggregate *sum = merged.FindAggregate(total);
        const ProfileAggregate *gauge = merged.FindAggregate(last);
        const ProfileAggregate *max = merged.FindAggregate(peak);
        ok &= Check(sum && sum->value == 25 && gauge && gauge->value == 30 && max && max->value == 11,
                    "sum, last and max aggregates keep their distinct semantics");
        ok &= Check(merged.status.state == SampleState::Complete && merged.values.GetCount() == 6,
                    "raw values are preserved and frame completes");
        ok &= Check(merged.spans.GetCount() == 3 && merged.spans[0].context.span == 1 &&
                    merged.spans[1].context.parent == 1 && merged.spans[2].context.span == 3 &&
                    merged.spans[0].context.lane == 5 && merged.spans[2].context.lane == 7,
                    "span IDs and parent links are remapped without losing source lanes");

        // Overflow must not wrap into a small positive total.
        ProfileFrameRecorder high, low;
        if (!high.BeginFrame({1, 3}, policy, registry, 1) || !low.BeginFrame({1, 3}, policy, registry, 2))
            return Check(false, "overflow lanes begin");
        high.RecordValue(total, UINT64_MAX, context);
        low.RecordValue(total, 1, context);
        high.Seal();
        low.Seal();
        const ProfileFrameRecorder *overflow_lanes[] = {&high, &low};
        ProfileMergedFrame overflow;
        ok &= Check(MergeProfileLanes(registry, overflow_lanes, 2, overflow, 4, 4) &&
                    overflow.FindAggregate(total) &&
                    overflow.FindAggregate(total)->value == UINT64_MAX &&
                    overflow.FindAggregate(total)->status.state == SampleState::Error &&
                    overflow.FindAggregate(total)->status.reason == SampleReason::Overflow &&
                    overflow.status.reason == SampleReason::Overflow,
                    "counter overflow is explicit and saturates without wrapping");

        ProfileFrameRecorder open;
        if (!open.BeginFrame({1, 4}, policy, registry, 3))
            return Check(false, "open lane begins");
        const ProfileFrameRecorder *unsealed[] = {&open};
        ProfileMergedFrame reject;
        ok &= Check(!MergeProfileLanes(registry, unsealed, 1, reject, 4, 4) &&
                    !MergeProfileLanes(registry, nullptr, 0, reject, 4, 4),
                    "unsealed frame and empty lane set are rejected");
        return ok;
    }
}

int main()
{
    return TestLaneMerge() ? 0 : 1;
}
