#include <hgl/core/ProfileClock.h>
#include <hgl/core/ProfileRecorder.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;
using hgl::uint64;

namespace
{
    int g_failures = 0;
    int g_fail_line = 0;

    bool CheckImpl(bool ok, const char *what, int line)
    {
        if (!ok)
        {
            ++g_failures;
            g_fail_line = line;
            GLogError(u8"TestProfileRecorder: %s", what);
        }
        return ok;
    }
#define Check(ok, what) CheckImpl((ok), (what), __LINE__)

    ProfilePolicy MakePolicy(unsigned cpu_limit = 8, unsigned value_limit = 8)
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.filter.module_mask = (1u << 1) | (1u << 2);
        policy.filter.element_mask = (1u << 0) | (1u << 2);
        policy.filter.stage_mask = (1u << 0) | (1u << 1);
        policy.filter.frame_begin = 2;
        policy.filter.frame_end = 3;
        policy.budget.max_cpu_spans_per_frame = cpu_limit;
        policy.budget.max_values_per_frame = value_limit;
        policy.budget.max_pending_frames = 2;
        policy.budget.max_history_frames = 2;
        policy.dictionary_version = 1;
        return policy;
    }

    bool TestRecordValidation()
    {
        ProfileRegistry registry(8);
        const MetricID root = registry.Register({"CPU.Frame", MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        const MetricID child = registry.Register({"CPU.Draw", MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        const MetricID count = registry.Register({"Draw.Count", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        const MetricID resident = registry.Register({"Pool.Resident", MetricKind::Gauge, MetricUnit::Bytes, MetricAggregate::Last}).id;
        registry.Freeze();
        const FrameKey key{1, 2};
        ProfileFrameRecorder recorder;
        ProfilePolicy policy = MakePolicy(2, 3);
        bool ok = Check(recorder.BeginFrame(key, policy, registry, 11), "valid frame begins");
        SpanContext context;
        context.module_id = 1;
        context.element_type = 0;
        context.stage_id = 0;
        const SpanHandle root_handle = recorder.BeginSpan(root, context, 100);
        context.parent = root_handle.id;
        context.module_id = 2;
        context.element_type = 2;
        context.stage_id = 1;
        const SpanHandle child_handle = recorder.BeginSpan(child, context, 120);
        ok &= Check(root_handle.IsValid() && child_handle.IsValid() && root_handle.id != child_handle.id,
                    "nested spans receive distinct recorder-owned IDs");
        ok &= Check(!recorder.EndSpan(root_handle, 200), "open child prevents ending its parent");
        ok &= Check(recorder.EndSpan(child_handle, 140) && !recorder.EndSpan(child_handle, 150),
                    "child closes once and cannot be closed twice");
        context.parent = child_handle.id;
        ok &= Check(!recorder.BeginSpan(root, context, 130).IsValid(), "closed parent cannot accept more children");
        ok &= Check(recorder.EndSpan(root_handle, 200), "root closes after its child");

        context.parent = 0;
        context.module_id = 2;
        context.element_type = 0;
        context.stage_id = 1;
        ok &= Check(recorder.RecordValue(count, 0, context) && recorder.RecordValue(resident, 4096, context),
                    "real zero and resident values are recorded");
        ok &= Check(!recorder.RecordValue(root, 99, context) && !recorder.RecordValue(99, 1, context),
                    "duration cannot be written as a scalar count and unknown metric is rejected");
        context.module_id = 3;
        ok &= Check(!recorder.BeginSpan(child, context, 210).IsValid() &&
                    !recorder.RecordValue(count, 1, context), "filtered element/module is not recorded");
        context.module_id = 2;
        ok &= Check(!recorder.BeginSpan(child, context, 220).IsValid(), "span budget stops further writes");
        ok &= Check(recorder.BudgetDropped() == 1 && recorder.Filtered() == 2 && recorder.Rejected() == 5,
                    "filtered, rejected and budget drops are separate");
        recorder.Seal();
        ok &= Check(!recorder.BeginSpan(child, context, 230).IsValid() &&
                    !recorder.RecordValue(count, 2, context), "sealed frame rejects late writes");
        ok &= Check(!recorder.BeginFrame(key, policy, registry, 11), "sealed recorder cannot restart");
        ok &= Check(recorder.ResetForNextFrame() &&
                    recorder.BeginFrame({2, 3}, policy, registry, 11) &&
                    recorder.GetSpanCount() == 0 && recorder.GetValueCount() == 0,
                    "explicit reset permits a sealed recorder to begin the next frame");
        return ok;
    }

    bool TestOpenSpanAndBounds()
    {
        ProfileRegistry registry(4);
        const MetricID duration = registry.Register({"Open", MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        registry.Freeze();
        ProfilePolicy policy = MakePolicy();
        policy.filter.frame_end = 100;
        ProfileFrameRecorder recorder;
        const FrameKey key{3, 5};
        if (!recorder.BeginFrame(key, policy, registry, 1))
            return Check(false, "frame for open-span test begins");
        SpanContext context;
        context.module_id = 1;
        context.element_type = 0;
        context.stage_id = 0;
        const SpanHandle root = recorder.BeginSpan(duration, context, 50);
        context.parent = root.id;
        const SpanHandle child = recorder.BeginSpan(duration, context, 60);
        Check(!recorder.EndSpan(child, 55), "negative interval is rejected while retaining its invalid sample");
        const ProfileSpan *sample = recorder.GetSpan(static_cast<int>(child.id - 1));
        bool ok = Check(sample && sample->status.state == SampleState::Error &&
                        sample->status.reason == SampleReason::InvalidTiming, "negative interval cannot look complete");
        recorder.Seal();
        const ProfileSpan *open = recorder.GetSpan(static_cast<int>(root.id - 1));
        ok &= Check(recorder.Unfinished() == 1 && open && !open->open &&
                    open->status.state == SampleState::Error && open->status.reason == SampleReason::InvalidTiming,
                    "seal marks unfinished spans invalid");
        ProfileFrameRecorder filtered;
        ok &= Check(!filtered.BeginFrame({3, 101}, policy, registry, 1),
                    "frame range rejects new frames outside the policy");

        ProfilePolicy exact = policy;
        exact.filter.frame_end = 10;
        exact.budget.max_cpu_spans_per_frame = 1;
        exact.budget.max_values_per_frame = 1;
        const MetricID count = registry.Register({"Bound.Count", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum}).id;
        ProfileRegistry exact_registry(2);
        exact_registry.Register({"Bound.Duration", MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum});
        exact_registry.Register({"Bound.Count", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum});
        (void)count;
        (void)registry;
        exact_registry.Freeze();
        ProfileFrameRecorder bounded;
        SpanContext root_context;
        root_context.module_id = 1;
        if (!bounded.BeginFrame({4, 5}, exact, exact_registry, 2))
            return Check(false, "exact budget frame begins");
        const SpanHandle only = bounded.BeginSpan(1, root_context, 5);
        const SpanHandle over = bounded.BeginSpan(1, root_context, 6);
        ok &= Check(only.IsValid() && !over.IsValid() && bounded.GetSpanCount() == 1 &&
                    bounded.BudgetDropped() == 1,
                    "exact span capacity accepts one record then reports the overflow");
        bounded.EndSpan(only, 8);
        ok &= Check(bounded.RecordValue(2, 0, root_context) && !bounded.RecordValue(2, 1, root_context) &&
                    bounded.GetValueCount() == 1 && bounded.GetValue(0)->value == 0 &&
                    bounded.BudgetDropped() == 2,
                    "exact value capacity keeps real zero and drops only beyond the bound");
        return ok;
    }
    uint64 FakeClock(void *context)
    {
        return (*static_cast<uint64 *>(context))++;
    }

    bool TestClockAndExclusiveTime()
    {
        ProfileRegistry registry(6);
        const MetricID root = registry.Register({"Scope.Root", MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        const MetricID child = registry.Register({"Scope.Child", MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        registry.Freeze();
        ProfilePolicy policy = MakePolicy();
        ProfileFrameRecorder recorder;
        if (!recorder.BeginFrame({1, 2}, policy, registry, 9))
            return Check(false, "clock frame begins");
        uint64 tick = 10;
        SpanContext context;
        context.module_id = 1;
        context.element_type = 0;
        context.stage_id = 0;
        {
            CpuSpanScope outer(recorder, root, context, FakeClock, &tick);
            context.parent = outer.Id();
            {
                CpuSpanScope first(recorder, child, context, FakeClock, &tick);
            }
            {
                CpuSpanScope second(recorder, child, context, FakeClock, &tick);
            }
        }
        bool ok = Check(recorder.GetSpanCount() == 3 && tick == 16, "enabled scopes read the clock only at boundaries");
        const ProfileSpan *root_span = recorder.GetSpan(0);
        ok &= Check(root_span && root_span->begin_ns == 10 && root_span->end_ns == 15,
                    "outer scope preserves its wall-clock inclusive interval");
        const SpanExclusiveResult result = ComputeExclusiveNs(recorder.GetSpan(0), recorder.GetSpanCount(), 0);
        ok &= Check(result.valid && result.ns == 3, "exclusive time subtracts direct child intervals");

        // Overlapping children must be merged, not counted twice.
        ProfileFrameRecorder overlap;
        if (!overlap.BeginFrame({2, 2}, policy, registry, 10))
            return Check(false, "overlap frame begins");
        SpanContext a;
        a.module_id = 1;
        const SpanHandle parent = overlap.BeginSpan(root, a, 100);
        a.parent = parent.id;
        const SpanHandle c1 = overlap.BeginSpan(child, a, 110);
        const SpanHandle c2 = overlap.BeginSpan(child, a, 120);
        overlap.EndSpan(c1, 140);
        overlap.EndSpan(c2, 150);
        overlap.EndSpan(parent, 160);
        const SpanExclusiveResult overlap_result = ComputeExclusiveNs(overlap.GetSpan(0), overlap.GetSpanCount(), 0);
        ok &= Check(overlap_result.valid && overlap_result.ns == 20, "overlapping children are counted once");

        ProfileFrameRecorder off;
        policy.level = ProfileLevel::Off;
        uint64 untouched = 77;
        ok &= Check(!off.BeginFrame({1, 2}, policy, registry, 1), "disabled policy does not begin a frame");
        CpuSpanScope no_scope(off, root, a, FakeClock, &untouched);
        ok &= Check(!no_scope.IsValid() && untouched == 77 && off.GetSpanCount() == 0,
                    "disabled sampling never reads the clock");
        return ok;
    }
}

int main()
{
    const bool first = TestRecordValidation();
    const bool second = TestOpenSpanAndBounds();
    const bool third = TestClockAndExclusiveTime();
    return first && second && third ? 0 : 1;
}
