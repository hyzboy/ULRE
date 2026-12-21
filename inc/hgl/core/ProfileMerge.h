#pragma once

#include <hgl/core/ProfileRecorder.h>

namespace hgl::profile
{
    struct ProfileAggregate
    {
        MetricID metric = 0;
        uint64 value = 0;
        SampleStatus status;
        uint32 contributors = 0;
    };

    struct ProfileMergedFrame
    {
        FrameKey key;
        ValueArray<ProfileSpan> spans;
        ValueArray<ProfileValue> values;
        ValueArray<ProfileAggregate> aggregates;
        SampleStatus status;

        void Clear()
        {
            key = {};
            spans.Clear();
            values.Clear();
            aggregates.Clear();
            status = {};
        }
        const ProfileAggregate *FindAggregate(MetricID metric) const
        {
            for (int i = 0; i < aggregates.GetCount(); ++i)
                if (aggregates[i].metric == metric)
                    return &aggregates[i];
            return nullptr;
        }
    };

    // Merges sealed producer lanes of one frame. Spans are copied with global IDs and parent remaps;
    // raw values retain their source lane. Aggregates sum counters with overflow checks, take peak
    // maxima, and select the last gauge by deterministic (sequence, lane) order.
    inline bool MergeProfileLanes(const ProfileRegistry &frozen_registry,
                                  const ProfileFrameRecorder *const *lanes, int lane_count,
                                  ProfileMergedFrame &out, uint32 max_spans, uint32 max_values)
    {
        out.Clear();
        if (!frozen_registry.IsFrozen() || !lanes || lane_count <= 0 || max_spans == 0 || max_values == 0)
            return false;
        const FrameKey key = lanes[0]->Key();
        if (!key.IsValid() || !lanes[0]->IsSealed())
            return false;
        for (int l = 0; l < lane_count; ++l)
        {
            if (!lanes[l] || !lanes[l]->IsSealed() || !(lanes[l]->Key() == key))
            {
                out.status = {SampleState::Error, SampleReason::Conflict};
                return false;
            }
        }

        out.key = key;
        out.status = {SampleState::Complete, SampleReason::None};
        out.spans.Reserve(static_cast<int>(max_spans));
        out.values.Reserve(static_cast<int>(max_values));
        uint64 next_span = 1;
        bool complete = true;

        for (int l = 0; l < lane_count; ++l)
        {
            const ProfileFrameRecorder &lane = *lanes[l];
            ValueArray<uint64> remap;
            remap.Reserve(lane.GetSpanCount());
            for (int s = 0; s < lane.GetSpanCount(); ++s)
            {
                if (out.spans.GetCount() >= static_cast<int>(max_spans) || next_span == UINT64_MAX ||
                    next_span == 0)
                {
                    out.status = {SampleState::Partial, SampleReason::Capacity};
                    complete = false;
                    continue;
                }
                ProfileSpan copy = *lane.GetSpan(s);
                const uint64 old_id = copy.context.span;
                copy.context.span = next_span++;
                if (copy.context.parent != 0)
                {
                    const int p = copy.context.parent <= static_cast<uint64>(remap.GetCount())
                                      ? static_cast<int>(copy.context.parent - 1) : -1;
                    if (p < 0 || remap[p] == 0)
                    {
                        out.status = {SampleState::Error, SampleReason::Conflict};
                        return false;
                    }
                    copy.context.parent = remap[p];
                }
                remap.Add(copy.context.span);
                if (old_id == 0)
                {
                    out.status = {SampleState::Error, SampleReason::Conflict};
                    return false;
                }
                out.spans.Add(copy);
            }

            for (int v = 0; v < lane.GetValueCount(); ++v)
            {
                const ProfileValue &source = *lane.GetValue(v);
                if (out.values.GetCount() >= static_cast<int>(max_values))
                {
                    out.status = {SampleState::Partial, SampleReason::Capacity};
                    complete = false;
                    continue;
                }
                ProfileValue copy = source;
                copy.context.frame = key;
                out.values.Add(copy);

                MetricDefinition definition;
                if (!frozen_registry.Describe(copy.metric, definition))
                {
                    out.status = {SampleState::Error, SampleReason::Conflict};
                    return false;
                }
                ProfileAggregate *aggregate = nullptr;
                for (int a = 0; a < out.aggregates.GetCount(); ++a)
                {
                    if (out.aggregates[a].metric == copy.metric)
                    {
                        aggregate = &out.aggregates[a];
                        break;
                    }
                }
                if (!aggregate)
                {
                    ProfileAggregate fresh;
                    fresh.metric = copy.metric;
                    fresh.value = copy.value;
                    fresh.status = copy.status;
                    fresh.contributors = 1;
                    out.aggregates.Add(fresh);
                    if (copy.status.state != SampleState::Complete)
                        complete = false;
                    continue;
                }
                ++aggregate->contributors;
                if (copy.status.state != SampleState::Complete)
                {
                    if (aggregate->status.state == SampleState::Complete)
                        aggregate->status = copy.status;
                    complete = false;
                }
                switch (definition.aggregate)
                {
                case MetricAggregate::Sum:
                    if (aggregate->value > UINT64_MAX - copy.value)
                    {
                        aggregate->value = UINT64_MAX;
                        aggregate->status = {SampleState::Error, SampleReason::Overflow};
                        out.status = {SampleState::Error, SampleReason::Overflow};
                        complete = false;
                    }
                    else if (copy.status.state == SampleState::Complete)
                        aggregate->value += copy.value;
                    break;
                case MetricAggregate::Max:
                    if (copy.value > aggregate->value)
                        aggregate->value = copy.value;
                    break;
                case MetricAggregate::Last:
                    // Resolved after all raw values are collected, by (sequence, lane).
                    break;
                }
            }
        }

        // Last-values need the winning raw sequence/owner; recompute from raw values for determinism.
        for (int a = 0; a < out.aggregates.GetCount(); ++a)
        {
            ProfileAggregate &aggregate = out.aggregates[a];
            MetricDefinition definition;
            frozen_registry.Describe(aggregate.metric, definition);
            if (definition.aggregate != MetricAggregate::Last)
                continue;
            bool have = false;
            uint64 best_sequence = 0;
            uint64 best_lane = 0;
            for (int v = 0; v < out.values.GetCount(); ++v)
            {
                const ProfileValue &candidate = out.values[v];
                if (candidate.metric != aggregate.metric || candidate.status.state != SampleState::Complete)
                    continue;
                if (!have || candidate.sequence > best_sequence ||
                    (candidate.sequence == best_sequence && candidate.context.lane > best_lane))
                {
                    have = true;
                    best_sequence = candidate.sequence;
                    best_lane = candidate.context.lane;
                    aggregate.value = candidate.value;
                    aggregate.status = candidate.status;
                }
            }
        }
        out.status = complete ? SampleStatus{SampleState::Complete, SampleReason::None}
                              : (out.status.state == SampleState::Complete ? SampleStatus{SampleState::Partial, SampleReason::None} : out.status);
        return true;
    }
}
