#pragma once

#include<hgl/CoreType.h>
#include<cstddef>

namespace hgl::scene::impostor
{
    /// GPU directional demand feedback contract (I42-G3).
    /// One packet carries a <=64B header and a 2048-layer bitmap (256B).
    inline constexpr uint32_t kImpostorDemandMaxPackets = 16u;
    inline constexpr uint32_t kImpostorDemandMaxLayers = 2048u;
    inline constexpr uint32_t kImpostorDemandWordCount = kImpostorDemandMaxLayers / 32u;
    inline constexpr uint32_t kImpostorDemandHeaderBytes = 64u;
    inline constexpr uint32_t kImpostorDemandPacketBytes = kImpostorDemandHeaderBytes + kImpostorDemandWordCount * 4u;
    inline constexpr uint32_t kImpostorDemandFrameBytes = kImpostorDemandMaxPackets * kImpostorDemandPacketBytes;
    inline constexpr uint32_t kImpostorDemandFlagRequested = 1u;
    inline constexpr uint32_t kImpostorDemandFeedbackRingSlots = 4u;

    /// CPU-staged identity for one classifying request that may emit a packet.
    struct ImpostorDemandSource
    {
        uint64_t source_key = 0u;
        uint64_t binding_generation = 0u;
        uint32_t layer_count = 0u;
    };

    struct alignas(16) ImpostorDemandHeader
    {
        uint64_t source_key = 0u;
        uint64_t topology_generation = 0u;
        uint64_t binding_generation = 0u;
        uint64_t sequence_generation = 0u;
        uint64_t view_identity = 0u;
        uint32_t layer_count = 0u;
        uint32_t requested_count = 0u;
        uint32_t flags = 0u;
        uint32_t reserved[3] = {};
    };
    static_assert(sizeof(ImpostorDemandHeader) == kImpostorDemandHeaderBytes,
                  "ImpostorDemandHeader must be 64 bytes");
    static_assert(alignof(ImpostorDemandHeader) == 16u,
                  "ImpostorDemandHeader must be 16-byte aligned");

    struct alignas(16) ImpostorDemandPacket
    {
        ImpostorDemandHeader header;
        uint32_t words[kImpostorDemandWordCount] = {};
    };
    static_assert(sizeof(ImpostorDemandPacket) == kImpostorDemandPacketBytes,
                  "ImpostorDemandPacket must be 320 bytes");
    static_assert(offsetof(ImpostorDemandPacket, words) == kImpostorDemandHeaderBytes,
                  "ImpostorDemandPacket bitmap offset");
    static_assert(kImpostorDemandFrameBytes == 5120u,
                  "16 demand packets must stay within 5120 bytes");

    struct ImpostorDemandSlotPlan
    {
        uint32_t start = 0u;
        uint32_t count = 0u;
        uint32_t next_rotation = 0u;
    };

    /// Per-frame packet budget with round-robin source rotation when the
    /// eligible source count exceeds the fixed 16-packet budget.
    inline ImpostorDemandSlotPlan PlanImpostorDemandSlots(const uint32_t eligible_count,
                                                           const uint32_t rotation)
    {
        ImpostorDemandSlotPlan plan{};
        plan.count = eligible_count < kImpostorDemandMaxPackets
            ? eligible_count : kImpostorDemandMaxPackets;
        if (plan.count == 0u)
            return plan;
        if (eligible_count > plan.count)
        {
            plan.start = rotation % eligible_count;
            plan.next_rotation = (plan.start + plan.count) % eligible_count;
        }
        return plan;
    }
}
