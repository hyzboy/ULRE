#pragma once

#include <hgl/core/ProfileMerge.h>
#include <hgl/sync/Mutex.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::profile
{
    enum class ProfileSource : uint8 { Cpu = 0, Gpu, Resource, Count };
    constexpr uint32 kProfileSourceCount = static_cast<uint32>(ProfileSource::Count);

    struct FrameSnapshot
    {
        FrameKey key;
        FrameSource source;
        ProfilePolicy policy;
        uint64 serial = 0;
        uint64 revision = 0;
        SampleStatus overall;
        SampleStatus source_status[kProfileSourceCount];
        ProfileMergedFrame source_data[kProfileSourceCount];
    };

    struct StoredProfileSource
    {
        bool present = false;
        uint64 revision = 0;
        SampleStatus status;
        ProfileMergedFrame data;
    };

    struct StoredProfileFrame
    {
        FrameKey key;
        FrameSource source;
        ProfilePolicy policy;
        uint64 revision = 0;
        uint64 serial = 0;
        StoredProfileSource sources[kProfileSourceCount];
    };

    // Bounded pending/history storage. Published data is copied into immutable per-source slots;
    // readers receive a value copy and may keep it across later revisions and eviction.
    class ProfileFrameStore
    {
        mutable Mutex mutex;
        ManagedArray<StoredProfileFrame> pending;
        ManagedArray<StoredProfileFrame> history;
        uint64 next_serial = 1;
        uint64 evicted = 0;
        uint64 evicted_through_serial = 0;
        uint64 rejected = 0;
        uint64 duplicate = 0;
        uint64 stale = 0;
        uint64 aborted = 0;

        static SampleStatus Overall(const StoredProfileFrame &frame)
        {
            bool pending_any = false;
            bool any_present = false;
            SampleStatus result{SampleState::Complete, SampleReason::None};
            for (uint32 i = 0; i < kProfileSourceCount; ++i)
            {
                const StoredProfileSource &source = frame.sources[i];
                if (!source.present)
                    continue;
                any_present = true;
                if (source.status.state == SampleState::Pending)
                {
                    pending_any = true;
                    continue;
                }
                if (source.status.state == SampleState::Error)
                    return source.status;
                if (source.status.state != SampleState::Complete &&
                    result.state == SampleState::Complete)
                    result = source.status;
            }
            if (pending_any)
                return {SampleState::Pending, SampleReason::None};
            if (!any_present)
                return {SampleState::NotExecuted, SampleReason::None};
            return result;
        }

        StoredProfileFrame *FindLocked(const FrameKey &key)
        {
            for (int i = 0; i < pending.GetCount(); ++i)
                if (pending[i]->key == key)
                    return pending[i];
            for (int i = 0; i < history.GetCount(); ++i)
                if (history[i]->key == key)
                    return history[i];
            return nullptr;
        }

        const StoredProfileFrame *FindLocked(const FrameKey &key) const
        {
            for (int i = 0; i < pending.GetCount(); ++i)
                if (pending[i]->key == key)
                    return pending[i];
            for (int i = 0; i < history.GetCount(); ++i)
                if (history[i]->key == key)
                    return history[i];
            return nullptr;
        }

        static void CopySnapshot(const StoredProfileFrame &frame, FrameSnapshot &out)
        {
            out.key = frame.key;
            out.source = frame.source;
            out.policy = frame.policy;
            out.serial = frame.serial;
            out.revision = frame.revision;
            out.overall = Overall(frame);
            for (uint32 i = 0; i < kProfileSourceCount; ++i)
            {
                out.source_status[i] = frame.sources[i].status;
                out.source_data[i] = frame.sources[i].data;
            }
        }

    public:
        bool Begin(const FrameKey &key, const FrameSource &source, const ProfilePolicy &policy)
        {
            if (!key.IsValid() || !policy.IsValid() ||
                policy.budget.max_pending_frames == 0 || policy.budget.max_history_frames == 0)
            {
                MutexLock lock(&mutex);
                ++rejected;
                return false;
            }
            MutexLock lock(&mutex);
            if (FindLocked(key) != nullptr ||
                pending.GetCount() >= static_cast<int>(policy.budget.max_pending_frames))
            {
                ++rejected;
                return false;
            }
            StoredProfileFrame *entry = pending.Create();
            if (!entry)
            {
                ++rejected;
                return false;
            }
            entry->key = key;
            entry->source = source;
            entry->policy = policy;
            entry->serial = next_serial++;
            entry->revision = 1;
            for (uint32 i = 0; i < kProfileSourceCount; ++i)
                entry->sources[i].status = {SampleState::NotExecuted, SampleReason::None};
            return true;
        }

        bool Abort(const FrameKey &key)
        {
            MutexLock lock(&mutex);
            for (int i = 0; i < pending.GetCount(); ++i)
            {
                if (pending[i]->key == key)
                {
                    pending.DeleteOwnedElementAtPosition(i);
                    ++aborted;
                    return true;
                }
            }
            ++rejected;
            return false;
        }

        bool Seal(const FrameKey &key)
        {
            MutexLock lock(&mutex);
            for (int i = 0; i < pending.GetCount(); ++i)
            {
                StoredProfileFrame *entry = pending[i];
                if (!(entry->key == key))
                    continue;
                const int history_capacity = static_cast<int>(entry->policy.budget.max_history_frames);
                if (history.GetCount() >= history_capacity)
                {
                    if (history[0]->serial > evicted_through_serial)
                        evicted_through_serial = history[0]->serial;
                    history.DeleteOwnedElementAtPosition(0);
                    ++evicted;
                }
                StoredProfileFrame *moved = pending.DetachElementAtPosition(i);
                history.Add(moved);
                return true;
            }
            ++rejected;
            return false;
        }

        bool Publish(const FrameKey &key, ProfileSource source, const ProfileMergedFrame &data,
                     SampleStatus status, uint64 source_revision = 1)
        {
            if (static_cast<uint32>(source) >= kProfileSourceCount || source_revision == 0 ||
                (data.key.IsValid() && !(data.key == key)))
                return false;
            MutexLock lock(&mutex);
            StoredProfileFrame *found = FindLocked(key);
            if (!found)
                return false;
            StoredProfileSource &slot = found->sources[static_cast<uint32>(source)];
            if (slot.present && source_revision < slot.revision)
            {
                ++stale;
                return false;
            }
            if (slot.present && source_revision == slot.revision)
            {
                ++duplicate;
                return false;
            }
            slot.present = true;
            slot.revision = source_revision;
            slot.status = status;
            slot.data = data;
            slot.data.key = key;
            ++found->revision;
            return true;
        }

        bool GetSnapshot(const FrameKey &key, FrameSnapshot &out) const
        {
            MutexLock lock(&mutex);
            const StoredProfileFrame *frame = FindLocked(key);
            if (!frame)
                return false;
            CopySnapshot(*frame, out);
            return true;
        }

        bool GetSourceSnapshot(const FrameKey &key, ProfileSource source, uint64 revision,
                               FrameSnapshot &out) const
        {
            if (static_cast<uint32>(source) >= kProfileSourceCount)
                return false;
            MutexLock lock(&mutex);
            const StoredProfileFrame *frame = FindLocked(key);
            if (!frame || revision == 0 || frame->revision < revision)
                return false;
            CopySnapshot(*frame, out);
            return true;
        }

        // Finds the newest history frame matching a predicate over its published value.
        template<typename Predicate>
        bool FindLatest(Predicate predicate, FrameSnapshot &out) const
        {
            MutexLock lock(&mutex);
            for (int i = history.GetCount() - 1; i >= 0; --i)
            {
                FrameSnapshot candidate;
                CopySnapshot(*history[i], candidate);
                if (predicate(candidate))
                {
                    out = candidate;
                    return true;
                }
            }
            return false;
        }

        bool GetHistorySnapshot(int index, FrameSnapshot &out) const
        {
            MutexLock lock(&mutex);
            if (index < 0 || index >= history.GetCount())
                return false;
            CopySnapshot(*history[index], out);
            return true;
        }

        bool ReadHistoryAfterSerial(uint64 after_serial, FrameSnapshot &out, bool &gap) const
        {
            gap = false;
            MutexLock lock(&mutex);
            for (int i = 0; i < history.GetCount(); ++i)
            {
                const StoredProfileFrame &frame = *history[i];
                if (frame.serial <= after_serial)
                    continue;
                // A pending or aborted Begin consumes a serial but is not history loss.
                // Only an actually evicted sealed frame creates an explicit gap.
                if (evicted_through_serial > after_serial)
                    gap = true;
                CopySnapshot(frame, out);
                return true;
            }
            if (evicted_through_serial > after_serial)
                gap = true;
            return false;
        }

        bool ReadByKeyAndRevision(const FrameKey &key, uint64 revision, FrameSnapshot &out) const
        {
            MutexLock lock(&mutex);
            const StoredProfileFrame *frame = FindLocked(key);
            if (!frame || revision == 0 || revision > frame->revision)
                return false;
            CopySnapshot(*frame, out);
            return true;
        }

        uint64 LatestSerial() const
        {
            MutexLock lock(&mutex);
            return history.GetCount() ? history[history.GetCount() - 1]->serial : evicted_through_serial;
        }
        int PendingCount() const { MutexLock lock(&mutex); return pending.GetCount(); }
        int HistoryCount() const { MutexLock lock(&mutex); return history.GetCount(); }
        uint64 Evicted() const { MutexLock lock(&mutex); return evicted; }
        uint64 Rejected() const { MutexLock lock(&mutex); return rejected; }
        uint64 Duplicate() const { MutexLock lock(&mutex); return duplicate; }
        uint64 Stale() const { MutexLock lock(&mutex); return stale; }
        uint64 Aborted() const { MutexLock lock(&mutex); return aborted; }
    };
}
