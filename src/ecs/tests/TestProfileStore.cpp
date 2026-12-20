#include <hgl/core/ProfileFrameStore.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;
using hgl::uint32;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileStore: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy(uint32 pending = 2, uint32 history = 2)
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 8;
        policy.budget.max_values_per_frame = 8;
        policy.budget.max_pending_frames = pending;
        policy.budget.max_history_frames = history;
        return policy;
    }

    bool TestStoreBudgetsAndSources()
    {
        ProfileFrameStore store;
        const ProfilePolicy policy = MakePolicy();
        const FrameSource source{1, 1, 2};
        bool ok = Check(store.Begin({1, 1}, source, policy) && store.Begin({1, 2}, source, policy),
                        "pending budget admits frames up to capacity");
        ok &= Check(!store.Begin({1, 3}, source, policy) && store.PendingCount() == 2 &&
                    store.Rejected() == 1, "pending budget rejects overflow without evicting live frames");
        ok &= Check(!store.Begin({1, 1}, source, policy) && store.Rejected() == 2,
                    "duplicate live frame key is rejected");
        FrameSnapshot snap;
        ok &= Check(store.GetSnapshot({1, 1}, snap) && snap.overall.state == SampleState::NotExecuted &&
                    snap.source_status[0].state == SampleState::NotExecuted &&
                    snap.source_status[2].state == SampleState::NotExecuted,
                    "unpublished frame is NotExecuted rather than numeric zero");

        ProfileMergedFrame data;
        data.key = {1, 1};
        data.status = {SampleState::Complete, SampleReason::None};
        ProfileMergedFrame wrong_key = data;
        wrong_key.key = {1, 2};
        ok &= Check(!store.Publish({1, 1}, ProfileSource::Cpu, wrong_key, {SampleState::Complete, SampleReason::None}, 1),
                    "result carrying another frame key cannot attach to this frame");
        ok &= Check(store.Publish({1, 1}, ProfileSource::Cpu, data, {SampleState::Pending, SampleReason::None}, 1),
                    "CPU publishes a Pending result");
        ok &= Check(store.GetSnapshot({1, 1}, snap) && snap.overall.state == SampleState::Pending,
                    "overall remains Pending while a published source is pending");
        ok &= Check(!store.Publish({1, 1}, ProfileSource::Cpu, data, {SampleState::Complete, SampleReason::None}, 1) &&
                    store.Duplicate() == 1, "same source revision cannot overwrite a snapshot");
        ok &= Check(!store.Publish({1, 1}, ProfileSource::Cpu, data, {SampleState::Complete, SampleReason::None}, 0),
                    "zero source revision is invalid");
        ok &= Check(store.Publish({1, 1}, ProfileSource::Gpu, data, {SampleState::Unsupported, SampleReason::UnsupportedSource}, 2) &&
                    store.GetSnapshot({1, 1}, snap) && snap.overall.state == SampleState::Pending,
                    "unsupported GPU result is explicit yet overall waits for CPU");
        ok &= Check(store.Publish({1, 1}, ProfileSource::Cpu, data, {SampleState::Complete, SampleReason::None}, 2),
                    "newer CPU revision is accepted");
        FrameSnapshot before = snap;
        FrameSnapshot after_update;
        ok &= Check(store.GetSnapshot({1, 1}, snap) && snap.revision == 4 &&
                    snap.overall.state == SampleState::Unsupported &&
                    snap.source_status[1].reason == SampleReason::UnsupportedSource,
                    "combined status propagates partial source capability");
        before.overall.state = SampleState::Complete;
        ok &= Check(store.GetSnapshot({1, 1}, after_update) && after_update.revision == 4 &&
                    after_update.source_status[1].reason == SampleReason::UnsupportedSource,
                    "reader copies are independent values");
        ok &= Check(store.Abort({1, 2}) && !store.Abort({1, 2}) && store.Aborted() == 1,
                    "abort handles only a live pending frame once");

        ProfileFrameStore history_store;
        const FrameKey f1{2, 1}, f2{2, 2}, f3{2, 3};
        if (!history_store.Begin(f1, source, policy) || !history_store.Begin(f2, source, policy))
            return Check(false, "history frames begin");
        ok &= Check(history_store.Seal(f1) && history_store.Seal(f2) && history_store.HistoryCount() == 2,
                    "seal moves frames into history");
        ProfileMergedFrame history_data = data;
        history_data.key = f1;
        ok &= Check(history_store.Publish(f1, ProfileSource::Cpu, history_data, {SampleState::Complete, SampleReason::None}, 1) &&
                    history_store.GetSnapshot(f1, snap) && snap.revision == 2,
                    "late GPU/resource publication can update a history frame under a new revision");
        FrameSnapshot held;
        if (!history_store.GetSnapshot(f1, held))
            return Check(false, "held snapshot captured");
        ProfileFrameStore zero_budget;
        ProfilePolicy invalid_policy = policy;
        invalid_policy.budget.max_history_frames = 0;
        ok &= Check(!zero_budget.Begin(f3, source, invalid_policy), "zero budget cannot start a stored frame");
        ProfileFrameStore ring;
        const ProfilePolicy ring_policy = MakePolicy(2, 1);
        if (!ring.Begin(f1, source, ring_policy) || !ring.Seal(f1) ||
            !ring.Begin(f2, source, ring_policy) || !ring.Seal(f2) ||
            !ring.GetSnapshot(f2, snap) || ring.Evicted() != 1)
            return Check(false, "history evicts oldest frame at budget");
        ok &= Check(held.key == f1 && ring.GetSnapshot(f2, snap) && !ring.GetSnapshot(f1, snap),
                    "retained reader value survives eviction while store reports the missing key");
        ProfileMergedFrame late = data;
        late.key = f1;
        ok &= Check(!ring.Publish(f1, ProfileSource::Gpu, late, {SampleState::Complete, SampleReason::None}, 1) &&
                    !ring.GetSnapshot(f1, snap) && ring.GetSnapshot(f2, snap),
                    "late result for an evicted frame cannot attach to the newer frame");
        return ok;
    }
}

int main()
{
    return TestStoreBudgetsAndSources() ? 0 : 1;
}
