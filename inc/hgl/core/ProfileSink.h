#pragma once

#include <hgl/type/String.h>

namespace hgl::profile
{
    // Optional observer at the existing profiler write boundaries. It never owns the old tables.
    class ProfileThreadSink
    {
    public:
        virtual ~ProfileThreadSink() = default;
        virtual void OnSlotDuration(uint32_t slot, uint64_t ns) = 0;
        virtual void OnSlotCount(uint32_t slot, uint64_t count) = 0;
        virtual void OnSystem(const AnsiString &name, const AnsiString &module,
                              uint32_t phase, uint64_t ns) = 0;
    };

    inline thread_local ProfileThreadSink *g_profile_thread_sink = nullptr;

    inline ProfileThreadSink *GetProfileThreadSink()
    {
        return g_profile_thread_sink;
    }

    class ScopedProfileThreadSink
    {
        ProfileThreadSink *previous;

    public:
        explicit ScopedProfileThreadSink(ProfileThreadSink *sink)
            : previous(g_profile_thread_sink)
        {
            g_profile_thread_sink = sink;
        }
        ScopedProfileThreadSink(const ScopedProfileThreadSink &) = delete;
        ScopedProfileThreadSink &operator=(const ScopedProfileThreadSink &) = delete;
        ~ScopedProfileThreadSink()
        {
            g_profile_thread_sink = previous;
        }
    };
}
