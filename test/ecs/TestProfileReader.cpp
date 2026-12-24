#include <hgl/core/ProfileFrameReader.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileReader: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 8;
        policy.budget.max_values_per_frame = 8;
        policy.budget.max_pending_frames = 2;
        policy.budget.max_history_frames = 2;
        return policy;
    }
}

int main()
{
    const FrameSource source{1, 1, 1};
    const ProfilePolicy policy = MakePolicy();
    ProfileFrameStore store;
    bool ok = Check(store.Begin({1, 1}, source, policy) && store.Seal({1, 1}), "frame one stored");
    ProfileReadCursor overlay(store);
    ProfileReadCursor bridge(store);
    FrameSnapshot snap;
    ok &= Check(overlay.Poll(snap) && snap.key == FrameKey{1, 1} && snap.serial == 1 &&
                overlay.Delivered() == 1 && overlay.Gaps() == 0,
                "cursor delivers first history frame with no gap");
    ok &= Check(!overlay.Poll(snap) && overlay.Delivered() == 1, "empty history returns no duplicate");
    ok &= Check(store.Begin({1, 2}, source, policy) && store.Seal({1, 2}) &&
                overlay.Poll(snap) && snap.key == FrameKey{1, 2} && snap.serial == 2,
                "same cursor advances to next frame");
    ok &= Check(!overlay.Poll(snap) && bridge.Delivered() == 0,
                "first consumer advancing does not clear another consumer's position");
    FrameSnapshot bridge_snap;
    ok &= Check(bridge.Poll(bridge_snap) && bridge_snap.key == FrameKey{1, 1} &&
                bridge.Poll(bridge_snap) && bridge_snap.key == FrameKey{1, 2},
                "second consumer reads the same history independently");

    if (!store.Begin({1, 3}, source, policy) || !store.Seal({1, 3}) ||
        !store.Begin({1, 4}, source, policy) || !store.Seal({1, 4}))
        return Check(false, "ring frames stored");
    ok &= Check(overlay.Poll(snap) && snap.serial == 3 && overlay.Poll(snap) && snap.serial == 4 &&
                overlay.Gaps() == 0, "bounded ring does not create gaps while cursor keeps up");
    FrameSnapshot old_reader;
    ProfileReadCursor slow(store);
    // slow started at zero, after two evictions it must report a gap on first observation.
    // Reposition a fresh cursor before the eviction boundary using a new store read check.
    ok &= Check(store.GetSnapshot({1, 4}, snap) && snap.serial == 4 && snap.key == FrameKey{1, 4},
                "key lookup returns retained history frame");
    FrameSnapshot missing;
    ok &= Check(!store.GetSnapshot({1, 1}, missing), "evicted key is not backfilled");
    ProfileFrameStore seqlock;
    if (!seqlock.Begin({2, 1}, source, MakePolicy()) || !seqlock.Seal({2, 1}))
        return Check(false, "gap history prepared");
    ProfileReadCursor behind(seqlock);
    if (!seqlock.Begin({2, 2}, source, MakePolicy()) || !seqlock.Seal({2, 2}) ||
        !seqlock.Begin({2, 3}, source, MakePolicy()) || !seqlock.Seal({2, 3}))
        return Check(false, "gap history evicted");
    ok &= Check(behind.Poll(old_reader) && old_reader.serial == 2 && behind.Gaps() == 1 &&
                behind.Poll(old_reader) && old_reader.serial == 3 && behind.Gaps() == 1,
                "evicted frame becomes an explicit gap only once");

    // Service restart: detaching/re-attaching the consumer resets only its own cursor.
    behind.SetSource(&seqlock);
    ok &= Check(behind.Delivered() == 2 && behind.Gaps() == 1 && !behind.Poll(old_reader),
                "re-attaching same store is idempotent");
    behind.SetSource(nullptr);
    ok &= Check(behind.Delivered() == 0 && behind.Gaps() == 0 && !behind.Poll(old_reader),
                "detaching store resets cursor without touching store data");
    behind.SetSource(&seqlock);
    ok &= Check(behind.Poll(old_reader) && old_reader.key == FrameKey{2, 2},
                "reattached consumer observes retained history independently");

    // Two consumers polling the same revision observe identical snapshot values.
    ProfileReadCursor first_consumer(seqlock);
    ProfileReadCursor second_consumer(seqlock);
    FrameSnapshot first_snap;
    FrameSnapshot second_snap;
    ok &= Check(first_consumer.Poll(first_snap) && second_consumer.Poll(second_snap) &&
                first_snap.revision == second_snap.revision &&
                first_snap.key == second_snap.key &&
                first_snap.serial == second_snap.serial,
                "interleaved consumers read the same revision without interference");

    // Polling while a frame is still pending must neither report a false gap nor skip
    // that frame once it seals.
    ProfileFrameStore pending_store;
    ProfileReadCursor pending_cursor(pending_store);
    const FrameKey pending_key{3, 1};
    if (!pending_store.Begin(pending_key, source, MakePolicy()))
        return Check(false, "pending poll frame begins");
    FrameSnapshot pending_snap;
    ok &= Check(!pending_cursor.Poll(pending_snap) && pending_cursor.Gaps() == 0 &&
                pending_cursor.Delivered() == 0,
                "a pending-only store is not reported as an evicted gap");
    ok &= Check(pending_store.Seal(pending_key) && pending_cursor.Poll(pending_snap) &&
                pending_snap.key == pending_key && pending_snap.serial == 1 &&
                pending_cursor.Gaps() == 0 && pending_cursor.Delivered() == 1,
                "a frame polled while pending is delivered after it seals");
    FrameSnapshot pending_next;
    const FrameKey aborted_key{3, 2};
    const FrameKey sealed_key{3, 3};
    ok &= Check(pending_store.Begin(aborted_key, source, MakePolicy()) &&
                pending_store.Abort(aborted_key) && pending_cursor.Gaps() == 0 &&
                pending_store.Begin(sealed_key, source, MakePolicy()) &&
                !pending_cursor.Poll(pending_next) && pending_cursor.Gaps() == 0 &&
                pending_store.Seal(sealed_key) && pending_cursor.Poll(pending_next) &&
                pending_next.serial == 3 && pending_cursor.Gaps() == 0,
                "an aborted serial consumes an id but does not create a history gap");
    return ok ? 0 : 1;
}
