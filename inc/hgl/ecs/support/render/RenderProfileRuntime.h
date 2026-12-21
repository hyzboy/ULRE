#pragma once

#include <hgl/core/ProfileClock.h>
#include <hgl/core/ProfilePolicy.h>
#include <hgl/core/ProfileResourceLedgerAdapter.h>

namespace hgl::ecs::profile
{
    using namespace ::hgl::profile;

    enum class RenderProfileMetric : uint32
    {
        SystemUpdate = 0,
        SystemRender,
        PassExecute,
        ElementUpdate,
        ElementCollect,
        ElementBuild,
        ElementPublish,
        ElementUpload,
        ElementCull,
        ElementBatch,
        ElementBind,
        ElementRegisterUse,
        ElementRecord,
        ElementExecute,
        ElementRetire,
        ElementRecycle,
        ElementDestroy,
        ElementWait,
        ResourceAlloc,
        ResourceReturn,
        WorkInstances,
        WorkItems,
        WorkBones,
        WorkSubSteps,
        WorkBytes,
        Count
    };

    constexpr uint32 kRenderProfileDurationCount = static_cast<uint32>(RenderProfileMetric::WorkInstances);

    struct RenderProfileBuiltin
    {
        ResourceLedgerMetricIDs ledger_ids{};
        ProfileRegistry registry{static_cast<int>(RenderProfileMetric::Count) + 9};
        RenderProfileBuiltin()
        {
            static const char *names[] = {
                "Dispatch.SystemUpdate", "Dispatch.SystemRender", "Dispatch.PassExecute",
                "Element.Update", "Element.Collect", "Element.Build", "Element.Publish",
                "Element.Upload", "Element.Cull", "Element.Batch", "Element.Bind",
                "Element.RegisterUse", "Element.Record", "Element.Execute", "Element.Retire",
                "Element.Recycle", "Element.Destroy", "Element.Wait",
                "Resource.Alloc", "Resource.Return", "Work.Instances", "Work.Items",
                "Work.Bones", "Work.SubSteps", "Work.Bytes"
            };
            for (uint32 i = 0; i < static_cast<uint32>(RenderProfileMetric::Count); ++i)
            {
                if (i < kRenderProfileDurationCount)
                    (void)registry.Register({names[i], MetricKind::Duration, MetricUnit::Nanoseconds, MetricAggregate::Sum});
                else
                    (void)registry.Register({names[i], MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum});
            }
            ledger_ids = RegisterResourceLedgerMetrics(registry);
            registry.Freeze();
        }
    };

    inline RenderProfileBuiltin &Builtin()
    {
        static RenderProfileBuiltin builtin;
        return builtin;
    }

    inline MetricID RenderMetricID(RenderProfileMetric metric)
    {
        return static_cast<MetricID>(metric) + 1;
    }

    inline thread_local class RenderProfileRuntime *g_render_profile_current = nullptr;
    inline thread_local uint64 g_render_profile_parent = 0;

    // Engine-attached CPU dispatch recorder. One recorder exists per runner; dispatch scopes on
    // its render thread attach to Current(). It never owns GPU queries or resource lifetimes.
    class RenderProfileRuntime
    {
        ProfileFrameRecorder recorder;
        uint64 next_correlation = 1;
        uint64 frames = 0;
        uint64 aborted = 0;
        bool active = false;

    public:
        RenderProfileRuntime() = default;
        RenderProfileRuntime(const RenderProfileRuntime &) = delete;
        RenderProfileRuntime &operator=(const RenderProfileRuntime &) = delete;

        bool BeginFrame(const FrameKey &key, const ProfilePolicy &policy)
        {
            if (active || !key.IsValid() || !policy.IsValid() || policy.IsDisabled())
                return false;
            if (!recorder.ResetForNextFrame())
                return false;
            if (!recorder.BeginFrame(key, policy, Builtin().registry, 0))
                return false;
            active = true;
            next_correlation = 1;
            g_render_profile_current = this;
            g_render_profile_parent = 0;
            return true;
        }

        void FinishFrame(const bool was_aborted)
        {
            if (!active)
                return;
            recorder.Seal();
            active = false;
            if (was_aborted)
                ++aborted;
            else
                ++frames;
            if (g_render_profile_current == this)
            {
                g_render_profile_current = nullptr;
                g_render_profile_parent = 0;
            }
        }

        void SealFrame()
        {
            FinishFrame(false);
        }

        void AbortFrame()
        {
            FinishFrame(true);
        }

        bool IsActive() const { return active; }
        ProfileFrameRecorder &Recorder() { return recorder; }
        const ProfileFrameRecorder &Recorder() const { return recorder; }
        uint64 Frames() const { return frames; }
        uint64 AbortedFrames() const { return aborted; }
        uint64 NextCorrelation() { return next_correlation++; }

        SpanContext MakeContext(uint64 system = 0, uint64 view = 0, uint64 pass_instance = 0,
                                uint64 element_type = 0, uint64 element_instance = 0)
        {
            SpanContext context;
            context.system = system;
            context.view = view;
            context.pass_instance = pass_instance;
            context.element_type = element_type;
            context.element_instance = element_instance;
            context.correlation = NextCorrelation();
            return context;
        }

        void RecordCounter(RenderProfileMetric metric, uint64 value, uint64 system = 0)
        {
            if (!active || static_cast<uint32>(metric) < kRenderProfileDurationCount)
                return;
            SpanContext context = MakeContext(system);
            context.module_id = 10;
            context.stage_id = static_cast<uint32>(metric);
            recorder.RecordValue(RenderMetricID(metric), value, context);
        }

        static RenderProfileRuntime *Current() { return g_render_profile_current; }
    };

    class RenderProfileScope
    {
        uint64 previous_parent = 0;
        CpuSpanScope scope;

        static ProfileFrameRecorder &InactiveRecorder()
        {
            static thread_local ProfileFrameRecorder inactive;
            return inactive;
        }

        static SpanContext Prepare(RenderProfileRuntime *runtime, RenderProfileMetric metric, SpanContext context)
        {
            context.parent = g_render_profile_parent;
            context.module_id = 10;
            context.stage_id = static_cast<uint32>(metric);
            if (context.correlation == 0 && runtime && runtime->IsActive())
                context.correlation = runtime->NextCorrelation();
            return context;
        }

    public:
        RenderProfileScope(RenderProfileRuntime *runtime, RenderProfileMetric metric, SpanContext context)
            : previous_parent(g_render_profile_parent),
              scope(runtime && runtime->IsActive() ? runtime->Recorder() : InactiveRecorder(),
                    runtime && runtime->IsActive() ? RenderMetricID(metric) : 0,
                    Prepare(runtime, metric, context))
        {
            if (scope.IsValid())
                g_render_profile_parent = scope.Id();
        }

        RenderProfileScope(const RenderProfileScope &) = delete;
        RenderProfileScope &operator=(const RenderProfileScope &) = delete;

        ~RenderProfileScope()
        {
            if (scope.IsValid())
                g_render_profile_parent = previous_parent;
        }

        bool IsValid() const { return scope.IsValid(); }
    };
}
