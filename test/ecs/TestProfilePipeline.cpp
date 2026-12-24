#include <hgl/core/ProfileStream.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;
using hgl::uint64;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfilePipeline: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 8;
        policy.budget.max_values_per_frame = 8;
        policy.budget.max_pending_frames = 2;
        policy.budget.max_history_frames = 3;
        return policy;
    }
}

int main()
{
    ProfileFrameStore store;
    ProfileReadCursor first(store), second(store);
    ProfileStreamQueue stream(2);
    const ProfilePolicy policy = MakePolicy();
    uint64 published = 0, rejected = 0;
    bool ok = true;
    for (uint64 i = 1; i <= 400; ++i)
    {
        const FrameKey key{77, i};
        const FrameSource source{static_cast<uint64>(i & 1 ? 10 : 20), i, static_cast<uint64>(3)};
        if (!store.Begin(key, source, policy))
            return Check(false, "bounded pending frame begins");
        ProfileMergedFrame cpu;
        cpu.key = key;
        cpu.status = {SampleState::Complete, SampleReason::None};
        ProfileSpan span;
        span.context.frame = key;
        span.context.span = 1;
        span.context.lane = 5;
        span.context.domain = SpanDomain::CPU;
        span.metric = 1;
        span.begin_ns = i;
        span.end_ns = i + 1;
        span.status = {SampleState::Complete, SampleReason::None};
        cpu.spans.Add(span);
        if (!store.Publish(key, ProfileSource::Cpu, cpu, {SampleState::Pending, SampleReason::None}, 1))
            return Check(false, "CPU source publishes");
        // Out-of-order GPU arrives twice: old revision is rejected, matching revision is unique.
        ProfileMergedFrame gpu = cpu;
        if (!store.Publish(key, ProfileSource::Gpu, gpu, {SampleState::Complete, SampleReason::None}, 2))
            return Check(false, "GPU source publishes out of order");
        ok &= Check(!store.Publish(key, ProfileSource::Gpu, gpu, {SampleState::Complete, SampleReason::None}, 1) &&
                    !store.Publish(key, ProfileSource::Gpu, gpu, {SampleState::Complete, SampleReason::None}, 2),
                    "duplicate/stale GPU publication is rejected");
        (void)rejected;
        if (!store.Publish(key, ProfileSource::Cpu, cpu, {SampleState::Complete, SampleReason::None}, 2))
            return Check(false, "newer CPU CPU revision completes frame");
        if (!store.Seal(key))
            return Check(false, "completed frame seals");
        ++published;
        // Drain deterministic but slow readers; stream intentionally has a tiny budget.
        FrameSnapshot a, b;
        while (second.Poll(b))
        {
            ok &= Check(b.key.session == 77 && b.key.frame <= i, "second reader never reads a future frame");
        }
        while (first.Poll(a))
        {
            ok &= Check(a.key.session == 77 && a.revision >= 2 && a.overall.state == SampleState::Complete,
                        "each delivered frame retains its own key and final status");
            stream.Push(a, i <= 30);
        }
        ok &= Check(store.PendingCount() == 0 && store.HistoryCount() <= 3 &&
                    first.Gaps() <= published && stream.Dropped() <= published,
                    "bounded history and queue keep stable occupancy under load");
    }
    ok &= Check(rejected == 0 && published == 400 && store.Evicted() == 397 &&
                store.Duplicate() + store.Stale() > 0,
                "stress run preserved every frame without accepting duplicate results");
    return ok ? 0 : 1;
}
