#include <hgl/ecs/support/render/RenderProfileRuntime.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs::profile;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestRenderProfileDispatch: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 16;
        policy.budget.max_values_per_frame = 8;
        policy.budget.max_pending_frames = 1;
        policy.budget.max_history_frames = 1;
        return policy;
    }
}

int main()
{
    RenderProfileRuntime runtime;
    SpanContext noop_context;
    {
        RenderProfileScope inactive(&runtime, RenderProfileMetric::SystemUpdate, noop_context);
        bool ok = Check(!inactive.IsValid() && !runtime.IsActive(),
                        "inactive runtime does not create a dispatch span");
        if (!ok) return 1;
    }
    const FrameKey key{9, 1};
    RenderProfileRuntime active;
    bool ok = Check(active.BeginFrame(key, MakePolicy()), "runtime begins a profiled frame");
    ok &= Check(active.Current() == &active, "current dispatch runtime is available to render boundaries");
    {
        const auto system_ctx = active.MakeContext(0x100, 0, 0, 1, 0x100);
        RenderProfileScope system(&active, RenderProfileMetric::SystemUpdate, system_ctx);
        const auto pass_ctx = active.MakeContext(0x100, 3, 5, 2, 0x200);
        RenderProfileScope pass(&active, RenderProfileMetric::PassExecute, pass_ctx);
        const auto elem_ctx = active.MakeContext(0x100, 3, 5, 3, 0x300);
        RenderProfileScope elem(&active, RenderProfileMetric::ElementRecord, elem_ctx);
        ok &= Check(system.IsValid() && pass.IsValid() && elem.IsValid(),
                    "nested system/pass/element scopes are valid");
    }
    active.RecordCounter(RenderProfileMetric::WorkInstances, 7, 0x100);
    active.SealFrame();
    const ProfileFrameRecorder &rec = active.Recorder();
    ok &= Check(!active.IsActive() && active.Current() == nullptr && active.Frames() == 1 &&
                rec.IsSealed() && rec.GetSpanCount() == 3 && rec.GetValueCount() == 1 &&
                rec.GetValue(0)->metric == RenderMetricID(RenderProfileMetric::WorkInstances) &&
                rec.GetValue(0)->value == 7,
                "seal ends the frame and exposes recorded spans and workload counters");
    const ProfileSpan *system_span = rec.GetSpan(0);
    const ProfileSpan *pass_span = rec.GetSpan(1);
    const ProfileSpan *elem_span = rec.GetSpan(2);
    ok &= Check(system_span && pass_span && elem_span &&
                system_span->context.parent == 0 &&
                pass_span->context.parent == system_span->context.span &&
                elem_span->context.parent == pass_span->context.span &&
                system_span->context.system == 0x100 &&
                pass_span->context.view == 3 && pass_span->context.pass_instance == 5 &&
                elem_span->context.element_type == 3 && elem_span->context.element_instance == 0x300 &&
                system_span->context.correlation != pass_span->context.correlation &&
                pass_span->context.correlation != elem_span->context.correlation,
                "nested spans preserve unique system/view/pass/element attribution and correlation");
    RenderProfileRuntime aborted;
    if (!aborted.BeginFrame({9, 2}, MakePolicy()))
        return Check(false, "aborted frame begins");
    {
        RenderProfileScope scope(&aborted, RenderProfileMetric::SystemUpdate, aborted.MakeContext(1));
    }
    aborted.AbortFrame();
    ok &= Check(!aborted.IsActive() && aborted.AbortedFrames() == 1 &&
                aborted.Recorder().IsSealed(),
                "aborted frame closes its writer and is counted separately");

    // A long-lived runtime must record every frame, not only its first one.
    RenderProfileRuntime multi;
    for (uint64 frame = 1; frame <= 3; ++frame)
    {
        const FrameKey multi_key{12, frame};
        ok &= Check(multi.BeginFrame(multi_key, MakePolicy()), "runtime begins a later frame");
        {
            RenderProfileScope scope(&multi, RenderProfileMetric::SystemUpdate,
                                     multi.MakeContext(0x200));
            ok &= Check(scope.IsValid(), "later frame accepts dispatch scopes");
        }
        multi.RecordCounter(RenderProfileMetric::WorkInstances, frame, 0x200);
        if (frame == 2)
            multi.AbortFrame();
        else
            multi.SealFrame();
        const ProfileFrameRecorder &later = multi.Recorder();
        ok &= Check(later.IsSealed() && later.GetSpanCount() == 1 &&
                    later.GetValueCount() == 1 && later.Key() == multi_key &&
                    later.GetValue(0)->value == frame,
                    "each subsequent or aborted frame records its own key and values");
    }
    ok &= Check(multi.Frames() == 2 && multi.AbortedFrames() == 1,
                "multi-frame runtime counts sealed and aborted frames separately");
    return ok ? 0 : 1;
}
