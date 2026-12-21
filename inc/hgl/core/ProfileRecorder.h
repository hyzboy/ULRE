#pragma once

#include <hgl/core/ProfilePolicy.h>
#include <hgl/type/ValueArray.h>

namespace hgl::profile
{
    struct SpanHandle
    {
        uint64 id = 0;
        FrameKey frame;

        bool IsValid() const { return id != 0 && frame.IsValid(); }
    };

    // Single-writer CPU recording buffer. Capacity is reserved at frame start; records never allocate.
    class ProfileFrameRecorder
    {
        const ProfileRegistry *registry = nullptr;
        ProfilePolicy policy;
        FrameKey key;
        uint64 lane = 0;
        bool active = false;
        bool sealed = false;
        uint64 next_span_id = 1;
        uint64 next_value_sequence = 1;

        ValueArray<ProfileSpan> spans;
        ValueArray<ProfileValue> values;

        uint64 filtered = 0;
        uint64 rejected = 0;
        uint64 budget_dropped = 0;
        uint64 late_dropped = 0;
        uint64 unfinished = 0;

        bool ContextAllowed(SpanContext &context) const
        {
            if (!active || sealed || context.domain != SpanDomain::CPU)
                return false;
            if (context.frame.IsValid() && !(context.frame == key))
                return false;
            context.frame = key;
            context.lane = lane;
            return policy.filter.AcceptsBit(policy.filter.module_mask, context.module_id) &&
                   policy.filter.AcceptsBit(policy.filter.element_mask, static_cast<uint32>(context.element_type)) &&
                   policy.filter.AcceptsBit(policy.filter.stage_mask, context.stage_id);
        }

        bool MetricKind(MetricID id, MetricKind expected, MetricDefinition &definition) const
        {
            if (!registry || id == 0 || !registry->Describe(id, definition))
                return false;
            if (expected == MetricKind::Counter)
                return definition.kind != MetricKind::Duration;
            return definition.kind == expected;
        }

    public:
        // The registry must stay alive and frozen for the duration of the frame.
        bool BeginFrame(const FrameKey &frame_key, const ProfilePolicy &frame_policy,
                        const ProfileRegistry &frozen_registry, uint64 execution_lane)
        {
            if (active || !frame_key.IsValid() || !frozen_registry.IsFrozen())
                return false;
            if (!frame_policy.IsValid() || frame_policy.IsDisabled() ||
                !frame_policy.filter.AcceptsFrame(frame_key.frame) ||
                !frame_policy.filter.cpu)
                return false;

            registry = &frozen_registry;
            policy = frame_policy;
            key = frame_key;
            lane = execution_lane;
            active = true;
            sealed = false;
            next_span_id = 1;
            next_value_sequence = 1;
            spans.Clear();
            values.Clear();
            spans.Reserve(static_cast<int>(policy.budget.max_cpu_spans_per_frame));
            values.Reserve(static_cast<int>(policy.budget.max_values_per_frame));
            filtered = rejected = budget_dropped = late_dropped = unfinished = 0;
            return true;
        }

        SpanHandle BeginSpan(MetricID metric, SpanContext context, uint64 begin_ns)
        {
            if (!active || sealed || !ContextAllowed(context))
            {
                filter_reject();
                return {};
            }
            MetricDefinition definition;
            if (!MetricKind(metric, MetricKind::Duration, definition))
            {
                ++rejected;
                return {};
            }
            if (context.parent != 0)
            {
                const int parent_index = context.parent > 0 && context.parent <= static_cast<uint64>(spans.GetCount())
                                             ? static_cast<int>(context.parent - 1) : -1;
                if (parent_index < 0 || spans[parent_index].context.span != context.parent ||
                    !spans[parent_index].open)
                {
                    ++rejected;
                    return {};
                }
            }
            if (spans.GetCount() >= static_cast<int>(policy.budget.max_cpu_spans_per_frame))
            {
                ++budget_dropped;
                return {};
            }
            if (next_span_id == 0 || next_span_id == UINT64_MAX)
            {
                ++rejected;
                return {};
            }

            context.span = next_span_id++;
            context.domain = SpanDomain::CPU;
            context.lane = lane;
            context.frame = key;
            ProfileSpan span;
            span.context = context;
            span.metric = metric;
            span.begin_ns = begin_ns;
            span.open = true;
            span.status.state = SampleState::Pending;
            spans.Add(span);
            return {context.span, key};
        }

        bool EndSpan(SpanHandle handle, uint64 end_ns)
        {
            if (!handle.IsValid() || !(handle.frame == key) || !active || sealed)
            {
                ++late_dropped;
                return false;
            }
            if (handle.id > static_cast<uint64>(spans.GetCount()))
            {
                ++rejected;
                return false;
            }
            ProfileSpan &span = spans[static_cast<int>(handle.id - 1)];
            if (span.context.span != handle.id || !span.open)
            {
                ++rejected;
                return false;
            }
            // A parent cannot finish while a direct child still depends on it.
            for (int i = 0; i < spans.GetCount(); ++i)
            {
                if (spans[i].open && spans[i].context.parent == handle.id)
                {
                    ++rejected;
                    return false;
                }
            }
            span.open = false;
            span.end_ns = end_ns;
            if (end_ns < span.begin_ns)
            {
                span.status = {SampleState::Error, SampleReason::InvalidTiming};
                return false;
            }
            span.status = {SampleState::Complete, SampleReason::None};
            return true;
        }

        bool RecordValue(MetricID metric, uint64 value, SpanContext context,
                         SampleStatus status = {SampleState::Complete, SampleReason::None})
        {
            if (!active || sealed || !ContextAllowed(context))
            {
                filter_reject();
                return false;
            }
            MetricDefinition definition;
            if (!MetricKind(metric, MetricKind::Counter, definition))
            {
                ++rejected;
                return false;
            }
            if (values.GetCount() >= static_cast<int>(policy.budget.max_values_per_frame))
            {
                ++budget_dropped;
                return false;
            }
            context.span = 0;
            context.domain = SpanDomain::CPU;
            context.frame = key;
            context.lane = lane;
            ProfileValue record;
            record.context = context;
            record.metric = metric;
            record.value = value;
            record.sequence = next_value_sequence++;
            record.status = status;
            values.Add(record);
            return true;
        }

        // Seals the frame; forgetting to close a span is recorded rather than silently accepted.
        void Seal()
        {
            if (!active || sealed)
                return;
            sealed = true;
            for (int i = 0; i < spans.GetCount(); ++i)
            {
                if (!spans[i].open)
                    continue;
                spans[i].open = false;
                spans[i].status = {SampleState::Error, SampleReason::InvalidTiming};
                ++unfinished;
            }
        }

        // Explicit opt-in for a reusable single-writer recorder. A sealed frame cannot be
        // restarted implicitly; the owner must release it first so late writes stay rejected.
        bool ResetForNextFrame()
        {
            if (active && !sealed)
                return false;
            active = false;
            sealed = false;
            registry = nullptr;
            spans.Clear();
            values.Clear();
            return true;
        }

        bool IsActive() const { return active; }
        bool IsSealed() const { return sealed; }
        const FrameKey &Key() const { return key; }
        uint64 Lane() const { return lane; }
        int GetSpanCount() const { return spans.GetCount(); }
        int GetValueCount() const { return values.GetCount(); }
        const ProfileSpan *GetSpan(int index) const
        {
            return index >= 0 && index < spans.GetCount() ? &spans[index] : nullptr;
        }
        const ProfileValue *GetValue(int index) const
        {
            return index >= 0 && index < values.GetCount() ? &values[index] : nullptr;
        }
        uint64 Filtered() const { return filtered; }
        uint64 Rejected() const { return rejected; }
        uint64 BudgetDropped() const { return budget_dropped; }
        uint64 LateDropped() const { return late_dropped; }
        uint64 Unfinished() const { return unfinished; }

    private:
        void filter_reject()
        {
            if (active && !sealed)
                ++filtered;
            else
                ++late_dropped;
        }
    };
}
