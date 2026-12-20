#pragma once

#include<hgl/CoreType.h>
#include<hgl/type/Smart.h>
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
    inline constexpr uint32_t kImpostorDemandWireVersion = 2u;
    inline constexpr uint32_t kImpostorDemandWireVersionShift = 16u;
    inline constexpr uint32_t kImpostorDemandWireVersionMask = 0xFFu;
    inline constexpr uint32_t kImpostorDemandFlagAllowedMask =
        kImpostorDemandFlagRequested | (kImpostorDemandWireVersionMask << kImpostorDemandWireVersionShift);
    inline constexpr uint32_t kImpostorDemandFeedbackRingSlots = 4u;

    /// CPU-staged identity for one classifying request that may emit a packet.
    /// source_id is the normalized shared-source identity; the wire identity is
    /// a separately allocated subscription ticket, never the source hash.
    struct ImpostorDemandSource
    {
        uint64_t source_id = 0u;
        uint64_t binding_generation = 0u;
        uint64_t entity_identity = 0u;
        uint64_t layout_identity = 0u;
        uint32_t layer_count = 0u;
    };

    struct alignas(16) ImpostorDemandHeader
    {
        uint64_t subscription_ticket = 0u;
        uint64_t producer_domain = 0u;
        uint64_t topology_generation = 0u;
        uint64_t binding_generation = 0u;
        uint64_t sequence_generation = 0u;
        uint64_t view_identity = 0u;
        uint32_t layer_count = 0u;
        uint32_t requested_count = 0u;
        uint32_t flags = 0u;
        uint32_t reserved = 0u;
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

    /// Producer-side subscription identity. producer_domain, subscription_ticket
    /// and observer/route/entity identities prevent unrelated batches,
    /// producers or views from aliasing one another.
    struct ImpostorDemandSubscriptionKey
    {
        uint64_t source_id = 0u;
        uint64_t world_identity = 0u;
        uint64_t entity_identity = 0u;
        uint64_t observer_identity = 0u;
        uint64_t topology_generation = 0u;
        uint64_t binding_generation = 0u;
        uint64_t layout_identity = 0u;
        uint32_t layer_count = 0u;
        uint32_t route_subset = 0u;

        bool operator==(const ImpostorDemandSubscriptionKey &other) const
        {
            return source_id == other.source_id
                && world_identity == other.world_identity
                && entity_identity == other.entity_identity
                && observer_identity == other.observer_identity
                && topology_generation == other.topology_generation
                && binding_generation == other.binding_generation
                && layout_identity == other.layout_identity
                && layer_count == other.layer_count
                && route_subset == other.route_subset;
        }
    };

    /// Consumer-side active ticket record. source_id is local registry identity;
    /// the wire packet carries only the producer domain and subscription ticket.
    struct ImpostorDemandSubscription
    {
        uint64_t producer_domain = 0u;
        uint64_t subscription_ticket = 0u;
        uint64_t source_id = 0u;
        uint64_t topology_generation = 0u;
        uint64_t binding_generation = 0u;
        uint64_t view_identity = 0u;
        uint32_t layer_count = 0u;
    };

    /// Process-unique producer domains and non-reusable subscription tickets.
    uint64_t AllocateImpostorDemandProducerDomain();
    uint64_t AllocateImpostorDemandSubscriptionTicket();

    inline constexpr uint32_t kImpostorDemandMaxActiveTickets = 128u;

    class ImpostorDemandTicketRegistry final
    {
    public:
        explicit ImpostorDemandTicketRegistry(uint64_t producer_domain = 0u);
        ~ImpostorDemandTicketRegistry();

        ImpostorDemandTicketRegistry(const ImpostorDemandTicketRegistry &) = delete;
        ImpostorDemandTicketRegistry &operator=(const ImpostorDemandTicketRegistry &) = delete;

        uint64_t GetProducerDomain() const;
        uint64_t GetOrCreate(const ImpostorDemandSubscriptionKey &key);
        bool Release(uint64_t ticket);
        bool NextSequence(uint64_t ticket, uint64_t &out_sequence);
        bool Find(uint64_t ticket, ImpostorDemandSubscriptionKey &out_key,
                  uint64_t *out_sequence = nullptr) const;
        bool MakeSubscription(uint64_t ticket, ImpostorDemandSubscription &out) const;
        uint32_t GetActiveCount() const;
        void Clear();

    private:
        struct Impl;
        AutoDelete<Impl> impl_;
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
