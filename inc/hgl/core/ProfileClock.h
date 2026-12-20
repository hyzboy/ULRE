#pragma once

#include <hgl/core/ProfileRecorder.h>
#include <hgl/time/Time.h>

namespace hgl::profile
{
    using ProfileClockFn = uint64 (*)(void *);

    inline uint64 ProfileMonotonicNowNs(void *)
    {
        const uint64 us = GetMonotonicUs();
        return us > UINT64_MAX / 1000 ? UINT64_MAX : us * 1000;
    }

    // Scope timer. A failed BeginSpan never closes an outer span and never calls the end clock.
    class CpuSpanScope
    {
        ProfileFrameRecorder *recorder = nullptr;
        SpanHandle handle;
        ProfileClockFn clock = nullptr;
        void *clock_context = nullptr;

    public:
        CpuSpanScope(ProfileFrameRecorder &target, MetricID metric, SpanContext context,
                     ProfileClockFn now = ProfileMonotonicNowNs, void *now_context = nullptr)
            : recorder(&target), clock(now), clock_context(now_context)
        {
            if (recorder->IsActive() && !recorder->IsSealed() && clock)
                handle = recorder->BeginSpan(metric, context, clock(clock_context));
        }

        CpuSpanScope(const CpuSpanScope &) = delete;
        CpuSpanScope &operator=(const CpuSpanScope &) = delete;

        ~CpuSpanScope()
        {
            if (handle.IsValid() && clock)
                recorder->EndSpan(handle, clock(clock_context));
        }

        bool IsValid() const { return handle.IsValid(); }
        uint64 Id() const { return handle.id; }
    };

    struct SpanExclusiveResult
    {
        uint64 ns = 0;
        bool valid = false;
    };

    // Subtracts the union of direct same-lane children clipped to the parent interval.
    inline SpanExclusiveResult ComputeExclusiveNs(const ProfileSpan *spans, int count, int index)
    {
        SpanExclusiveResult result;
        if (!spans || index < 0 || index >= count)
            return result;
        const ProfileSpan &parent = spans[index];
        if (parent.open || parent.status.state != SampleState::Complete || parent.end_ns < parent.begin_ns)
            return result;

        struct Interval { uint64 begin; uint64 end; };
        ValueArray<Interval> intervals;
        for (int i = 0; i < count; ++i)
        {
            const ProfileSpan &child = spans[i];
            if (i == index || child.context.parent != parent.context.span ||
                child.context.lane != parent.context.lane || child.context.domain != parent.context.domain ||
                child.open || child.status.state != SampleState::Complete || child.end_ns < child.begin_ns)
                continue;
            const uint64 begin = child.begin_ns > parent.begin_ns ? child.begin_ns : parent.begin_ns;
            const uint64 end = child.end_ns < parent.end_ns ? child.end_ns : parent.end_ns;
            if (end <= begin)
                continue;
            Interval item{begin, end};
            int pos = intervals.GetCount();
            intervals.Add(item);
            while (pos > 0 && intervals[pos - 1].begin > item.begin)
            {
                intervals[pos] = intervals[pos - 1];
                --pos;
            }
            intervals[pos] = item;
        }

        uint64 covered = 0;
        uint64 run_begin = 0;
        uint64 run_end = 0;
        bool has_run = false;
        for (int i = 0; i < intervals.GetCount(); ++i)
        {
            const Interval &current = intervals[i];
            if (!has_run)
            {
                run_begin = current.begin;
                run_end = current.end;
                has_run = true;
            }
            else if (current.begin <= run_end)
            {
                if (current.end > run_end)
                    run_end = current.end;
            }
            else
            {
                covered += run_end - run_begin;
                run_begin = current.begin;
                run_end = current.end;
            }
        }
        if (has_run)
            covered += run_end - run_begin;
        result.ns = (parent.end_ns - parent.begin_ns) - covered;
        result.valid = true;
        return result;
    }
}
