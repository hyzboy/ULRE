#pragma once

#include <hgl/core/ProfilePolicy.h>

namespace hgl::profile
{
    class ProfileFrameCoordinator
    {
        FrameKeySequence sequence;
        FrameKey current;
        FrameSource source;
        ProfilePolicy policy;
        bool active = false;

    public:
        ProfileFrameCoordinator() = default;
        ProfileFrameCoordinator(const ProfileFrameCoordinator &) = delete;
        ProfileFrameCoordinator &operator=(const ProfileFrameCoordinator &) = delete;

        // Explicit logical frame start. A disabled policy still consumes a unique key;
        // producers use policy.IsDisabled() to skip sampling.
        [[nodiscard]] FrameKey BeginFrame(const FrameSource &frame_source)
        {
            if (active)
                return {};
            const FrameKey next = sequence.Next();
            if (!next.IsValid())
                return {};
            current = next;
            source = frame_source;
            policy = ProfileControl::Freeze();
            active = true;
            return current;
        }

        bool Seal(const FrameKey &key)
        {
            if (!active || !(current == key))
                return false;
            active = false;
            return true;
        }

        bool Abort(const FrameKey &key)
        {
            if (!active || !(current == key))
                return false;
            active = false;
            return true;
        }

        bool IsActive() const { return active; }
        FrameKey CurrentKey() const { return active ? current : FrameKey{}; }
        FrameSource CurrentSource() const { return active ? source : FrameSource{}; }
        ProfilePolicy CurrentPolicy() const { return active ? policy : ProfilePolicy{}; }
    };
}
