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

    bool TestPartialErrorsAndRecovery()
    {
        ProfileRegistry registry(4);
        const MetricID total = registry.Register({"Partial.Total", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        const MetricID peak = registry.Register({"Partial.Peak", MetricKind::Peak, MetricUnit::Bytes, MetricAggregate::Max}).id;
        registry.Freeze();
        ProfilePolicy policy = MakePolicy();
        ProfileFrameRecorder first, second;
        if (!first.BeginFrame({2, 6}, policy, registry, 10) || !second.BeginFrame({2, 6}, policy, registry, 11))
            return Check(false, "partial lanes begin");
        SpanContext context;
        first.RecordValue(total, 2, context);
        first.RecordValue(total, 3, context, {SampleState::Dropped, SampleReason::Capacity});
        second.RecordValue(total, 4, context);
        second.RecordValue(peak, 8, context);
        second.RecordValue(peak, 13, context, {SampleState::Error, SampleReason::BackendError});
        first.Seal();
        second.Seal();
        const ProfileFrameRecorder *lanes[] = {&first, &second};
        ProfileMergedFrame merged;
        bool ok = Check(MergeProfileLanes(registry, lanes, 2, merged, 8, 8), "partial inputs are retained");
        const ProfileAggregate *sum = merged.FindAggregate(total);
        ok &= Check(sum && sum->value == 6 && sum->status.state == SampleState::Dropped &&
                    sum->contributors == 3 && merged.status.state == SampleState::Partial,
                    "partial contributor state cannot become Complete or silently lose samples");

        // The first raw value of a metric must propagate its status exactly like later values.
        ProfileFrameRecorder first_bad, later_good;
        if (!first_bad.BeginFrame({2, 9}, policy, registry, 13) ||
            !later_good.BeginFrame({2, 9}, policy, registry, 14))
            return Check(false, "first-value status lanes begin");
        first_bad.RecordValue(total, 1, context, {SampleState::Error, SampleReason::BackendError});
        later_good.RecordValue(total, 2, context);
        first_bad.Seal();
        later_good.Seal();
        const ProfileFrameRecorder *reversed[] = {&first_bad, &later_good};
        ProfileMergedFrame reversed_merged;
        const ProfileAggregate *reversed_sum = nullptr;
        ok &= Check(MergeProfileLanes(registry, reversed, 2, reversed_merged, 8, 8) &&
                    (reversed_sum = reversed_merged.FindAggregate(total)) &&
                    reversed_sum->status.state == SampleState::Error &&
                    reversed_merged.status.state == SampleState::Partial,
                    "a non-complete first contributor cannot yield Complete frame status");
        ProfileMergedFrame only_bad;
        const ProfileFrameRecorder *single_bad[] = {&first_bad};
        ok &= Check(MergeProfileLanes(registry, single_bad, 1, only_bad, 8, 8) &&
                    only_bad.status.state == SampleState::Partial,
                    "a metric whose only contributor is non-complete is partial");
        const ProfileAggregate *max = merged.FindAggregate(peak);
        ok &= Check(max && max->value == 13 && max->status.state == SampleState::Error &&
                    max->status.reason == SampleReason::BackendError,
                    "peak retains max while propagating a contributor error");
        ProfileMergedFrame bounded;
        ok &= Check(MergeProfileLanes(registry, lanes, 2, bounded, 8, 1) &&
                    bounded.values.GetCount() == 1 && bounded.status.state == SampleState::Partial &&
                    bounded.status.reason == SampleReason::Capacity,
                    "merge budgets report explicit capacity loss");
        ProfileFrameRecorder other_frame;
        if (!other_frame.BeginFrame({2, 7}, policy, registry, 12))
            return Check(false, "second frame begins");
        other_frame.Seal();
        const ProfileFrameRecorder *mismatch[] = {&first, &other_frame};
        ProfileMergedFrame rejected;
        ok &= Check(!MergeProfileLanes(registry, mismatch, 2, rejected, 8, 8) &&
                    rejected.status.reason == SampleReason::Conflict,
                    "lanes from different frames cannot merge");

        ProfileRegistry unfrozen(2);
        (void)unfrozen.Register({"Recovery.Metric", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum});
        ProfileFrameRecorder recovering;
        ok &= Check(!recovering.BeginFrame({2, 8}, policy, unfrozen, 1),
                    "unfrozen dictionary rejects the frame");
        unfrozen.Freeze();
        ok &= Check(recovering.BeginFrame({2, 8}, policy, unfrozen, 1) && recovering.IsActive(),
                    "failed frame start leaves recorder reusable");
        return ok;
    }
}

int main()
{
    return TestLaneMerge() && TestPartialErrorsAndRecovery() ? 0 : 1;
}
