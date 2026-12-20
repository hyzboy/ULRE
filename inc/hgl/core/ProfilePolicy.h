#pragma once

#include <hgl/common/BuildFeatures.h>
#include <hgl/core/ProfileContract.h>
#include <hgl/debug/DebugChannel.h>
#include <hgl/sync/Mutex.h>

namespace hgl::profile
{
    enum class ProfileLevel : uint8
    {
        Off = 0, Summary, Standard, Detailed, Capture, Benchmark
    };

    constexpr uint32 kProfileMaxRecordsPerFrame = 1u << 20;
    constexpr uint32 kProfileMaxFrames = 1u << 16;

    struct ProfileFilter
    {
        uint32 module_mask = 0xFFFFFFFFu;
        uint32 element_mask = 0xFFFFFFFFu;
        uint32 stage_mask = 0xFFFFFFFFu;
        uint64 frame_begin = 0;
        uint64 frame_end = UINT64_MAX;
        bool cpu = true;
        bool gpu = true;
        bool resource = true;

        bool IsValid() const
        {
            return frame_begin <= frame_end && module_mask && element_mask && stage_mask &&
                   (cpu || gpu || resource);
        }

        bool AcceptsFrame(uint64 frame) const
        {
            return frame >= frame_begin && frame <= frame_end;
        }

        static bool AcceptsBit(uint32 mask, uint32 bit)
        {
            return bit < 32 && ((mask >> bit) & 1u);
        }
    };

    struct ProfilePolicy
    {
        ProfileLevel level = ProfileLevel::Off;
        ProfileFilter filter;
        ProfileBudget budget;
        uint32 dictionary_version = 0;

        bool IsDisabled() const
        {
            return level == ProfileLevel::Off ||
                   (budget.max_cpu_spans_per_frame == 0 && budget.max_gpu_spans_per_frame == 0 &&
                    budget.max_values_per_frame == 0);
        }

        bool IsValid() const
        {
            if (static_cast<uint8>(level) > static_cast<uint8>(ProfileLevel::Benchmark) || !filter.IsValid())
                return false;
            if (IsDisabled())
                return true;
            const uint64 records = static_cast<uint64>(budget.max_cpu_spans_per_frame) +
                                   budget.max_gpu_spans_per_frame;
            return records <= kProfileMaxRecordsPerFrame && budget.max_values_per_frame <= kProfileMaxRecordsPerFrame &&
                   budget.max_pending_frames <= kProfileMaxFrames && budget.max_history_frames <= kProfileMaxFrames;
        }
    };

    class ProfileControl
    {
        struct Store
        {
            Mutex mutex;
            ProfilePolicy published;
        };

        static Store &GetStore()
        {
            static Store store;
            return store;
        }

        static ProfilePolicy DefaultPolicy()
        {
            ProfilePolicy policy;
#if ULRE_ENABLE_PROFILING
            if (ULRE_DEBUG_ON(Perf))
            {
                policy.level = ProfileLevel::Summary;
                policy.budget.max_cpu_spans_per_frame = 128;
                policy.budget.max_values_per_frame = 256;
                policy.budget.max_pending_frames = 4;
                policy.budget.max_history_frames = 16;
            }
#endif
            return policy;
        }

    public:
        static constexpr bool IsCompiled()
        {
#if ULRE_ENABLE_PROFILING
            return true;
#else
            return false;
#endif
        }

        // False when unsupported, invalid, or compiled out. The previous valid policy stays intact.
        static bool SetPolicy(const ProfilePolicy &policy)
        {
            if (!IsCompiled() || !policy.IsValid())
                return false;
            Store &store = GetStore();
            MutexLock lock(&store.mutex);
            store.published = policy;
            return true;
        }

        static void ClearOverride()
        {
            Store &store = GetStore();
            MutexLock lock(&store.mutex);
            store.published = DefaultPolicy();
        }

        // The returned value is immutable for the caller's frame, regardless of later policy changes.
        static ProfilePolicy Freeze()
        {
            Store &store = GetStore();
            MutexLock lock(&store.mutex);
            return store.published;
        }

        static bool IsEnabled()
        {
            return IsCompiled() && !Freeze().IsDisabled();
        }
    };
}
