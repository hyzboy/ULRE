#include <hgl/core/ProfileRecorder.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;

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
        return ok;
    }
}

int main()
{
    const bool first = TestRecordValidation();
    const bool second = TestOpenSpanAndBounds();
    return first && second ? 0 : 1;
}
