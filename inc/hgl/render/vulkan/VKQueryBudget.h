#pragma once

#include <hgl/type/DataType.h>

namespace hgl::render::vulkan
{
    constexpr uint32_t kQueryFrameSlots = 8;
    constexpr uint32_t kQueryPassesPerFrame = 32;
    constexpr uint32_t kQueryScopesPerFrame = 64;

    struct QueryResetRange
    {
        uint32_t first = 0;
        uint32_t count = 0;
        bool IsValid() const { return count != 0 && first <= 0xFFFFFFFFu - count; }
    };

    inline uint32_t PassTimestampIndex(uint32_t frame_slot, uint32_t pass_index, uint32_t endpoint)
    {
        return (frame_slot * kQueryPassesPerFrame + pass_index) * 2u + endpoint;
    }

    inline uint32_t ScopeTimestampIndex(uint32_t frame_slot, uint32_t scope_index)
    {
        return (frame_slot * kQueryScopesPerFrame + scope_index) * 2u;
    }

    inline QueryResetRange PassResetRange(uint32_t frame_slot)
    {
        if (frame_slot >= kQueryFrameSlots)
            return {};
        return {frame_slot * kQueryPassesPerFrame * 2u, kQueryPassesPerFrame * 2u};
    }

    inline QueryResetRange ScopeResetRange(uint32_t frame_slot)
    {
        if (frame_slot >= kQueryFrameSlots)
            return {};
        return {frame_slot * kQueryScopesPerFrame * 2u, kQueryScopesPerFrame * 2u};
    }

    constexpr uint64_t kTotalPassQueries =
        static_cast<uint64_t>(kQueryFrameSlots) * kQueryPassesPerFrame * 2u;
    constexpr uint64_t kTotalScopeQueries =
        static_cast<uint64_t>(kQueryFrameSlots) * kQueryScopesPerFrame * 2u;
    static_assert(kTotalPassQueries <= 0xFFFFFFFFull && kTotalScopeQueries <= 0xFFFFFFFFull,
                  "query pool sizes must fit a 32-bit query index");
}
