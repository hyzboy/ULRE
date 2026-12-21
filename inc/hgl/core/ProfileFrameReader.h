#pragma once

#include <hgl/core/ProfileFrameStore.h>

namespace hgl::profile
{
    // Independent cursor per consumer. Polling never resets or consumes another consumer's stream.
    class ProfileReadCursor
    {
        const ProfileFrameStore *store = nullptr;
        uint64 last_serial = 0;
        uint64 delivered = 0;
        uint64 gaps = 0;

    public:
        ProfileReadCursor() = default;
        explicit ProfileReadCursor(const ProfileFrameStore &source) : store(&source) {}
        ProfileReadCursor(const ProfileReadCursor &) = delete;
        ProfileReadCursor &operator=(const ProfileReadCursor &) = delete;

        void SetSource(const ProfileFrameStore *source)
        {
            if (store == source)
                return;
            store = source;
            last_serial = 0;
            delivered = 0;
            gaps = 0;
        }

        // Returns true when a newer history frame was copied. A gap means evicted frames
        // between the previous cursor position and the returned frame were lost.
        bool Poll(FrameSnapshot &out)
        {
            if (!store)
                return false;
            bool gap = false;
            if (!store->ReadHistoryAfterSerial(last_serial, out, gap))
            {
                if (gap)
                {
                    ++gaps;
                    last_serial = store->LatestSerial();
                }
                return false;
            }
            if (gap)
                ++gaps;
            last_serial = out.serial;
            ++delivered;
            return true;
        }

        uint64 Delivered() const { return delivered; }
        uint64 Gaps() const { return gaps; }
    };
}
