#pragma once

#include <hgl/core/ProfileFrameReader.h>

namespace hgl::profile
{
    struct ProfileStreamHeader
    {
        uint32 version = 1;
        uint32 dictionary_version = 0;
        uint64 session = 0;
    };

    class ProfileStreamWriter
    {
    public:
        virtual ~ProfileStreamWriter() = default;
        virtual bool WriteHeader(const ProfileStreamHeader &header) = 0;
        virtual bool WriteDictionary(const ProfileRegistry &registry) = 0;
        virtual bool WriteFrame(const FrameSnapshot &frame, bool warmup) = 0;
    };

    struct ProfileStreamEntry
    {
        FrameSnapshot frame;
        bool warmup = false;
    };

    // Bounded off-hot-path queue. A slow consumer drops new entries and reports the loss;
    // it never stalls producers or mutates frame store snapshots.
    class ProfileStreamQueue
    {
        ManagedArray<ProfileStreamEntry> entries;
        const int capacity;
        uint64 pushed = 0;
        uint64 dropped = 0;

    public:
        explicit ProfileStreamQueue(int max_entries) : capacity(max_entries) {}
        ProfileStreamQueue(const ProfileStreamQueue &) = delete;
        ProfileStreamQueue &operator=(const ProfileStreamQueue &) = delete;

        bool Push(const FrameSnapshot &frame, bool warmup)
        {
            if (capacity <= 0 || entries.GetCount() >= capacity)
            {
                ++dropped;
                return false;
            }
            ProfileStreamEntry *entry = entries.Create();
            if (!entry)
            {
                ++dropped;
                return false;
            }
            entry->frame = frame;
            entry->warmup = warmup;
            ++pushed;
            return true;
        }

        bool Poll(const ProfileFrameStore &store, ProfileReadCursor &cursor, bool warmup)
        {
            FrameSnapshot frame;
            if (!cursor.Poll(frame))
                return false;
            Push(frame, warmup);
            return true;
        }

        int Count() const { return entries.GetCount(); }
        uint64 Pushed() const { return pushed; }
        uint64 Dropped() const { return dropped; }

        bool Drain(ProfileStreamWriter &writer, int max_entries)
        {
            int drained = 0;
            while (entries.GetCount() > 0 && (max_entries <= 0 || drained < max_entries))
            {
                const ProfileStreamEntry &entry = *entries[0];
                if (!writer.WriteFrame(entry.frame, entry.warmup))
                    return false;
                entries.DeleteAt(0);
                ++drained;
            }
            return true;
        }
    };

    inline bool WriteProfileStreamHeader(ProfileStreamWriter &writer, const ProfileRegistry &registry,
                                         uint64 session, uint32 dictionary_version)
    {
        ProfileStreamHeader header;
        header.dictionary_version = dictionary_version;
        header.session = session;
        return writer.WriteHeader(header) && writer.WriteDictionary(registry);
    }
}
