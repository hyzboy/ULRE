#pragma once

#include<hgl/scene/impostor/ImpostorDemand.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::impostor
{
    /// Context-owned host-frame feedback quota. All color/shadow producers and
    /// cascades on one GraphicsContext share 16 x 320 B per host frame. The
    /// ledger never waits; over-quota requests are denied and counted.
    class ImpostorFeedbackLedger final
    {
    public:
        static constexpr uint32_t kPacketBytes = kImpostorDemandPacketBytes;
        static constexpr uint32_t kMaxPacketsPerFrame = kImpostorDemandMaxPackets;
        static constexpr uint32_t kMaxBytesPerFrame = kImpostorDemandFrameBytes;

        ImpostorFeedbackLedger() = default;
        ~ImpostorFeedbackLedger() = default;

        ImpostorFeedbackLedger(const ImpostorFeedbackLedger &) = delete;
        ImpostorFeedbackLedger &operator=(const ImpostorFeedbackLedger &) = delete;

        void Clear();
        bool RegisterProducer(uint64_t producer_domain, uint64_t subscription_ticket);
        bool UnregisterProducer(uint64_t producer_domain, uint64_t subscription_ticket);
        bool HasProducer(uint64_t producer_domain, uint64_t subscription_ticket) const;
        uint32_t GetProducerCount() const;

        /// Starts a new host frame. Same token is idempotent and does not reset
        /// grants already made in that frame. Zero is ignored.
        void BeginHostFrame(uint64_t host_frame_token);
        uint64_t GetHostFrameToken() const { return current_frame_token_; }

        /// Reserves up to requested packets for one registered producer/ticket.
        /// Returns granted count (0..requested). The caller must have begun the
        /// exact host frame via BeginHostFrame; a mismatched token is denied and
        /// never advances/resets the ledger implicitly. Grants remain charged to
        /// the frame even if the producer is later unregistered.
        uint32_t Reserve(uint64_t host_frame_token,
                         uint64_t producer_domain, uint64_t subscription_ticket,
                         uint32_t requested_packets);

        uint32_t GetUsedPackets() const { return used_packets_; }
        uint32_t GetUsedBytes() const { return used_packets_ * kPacketBytes; }
        uint64_t GetBackpressureCount() const { return backpressure_events_; }
        uint64_t GetDeniedPackets() const { return denied_packets_; }
        uint64_t GetFrameIndex() const { return frame_index_; }

    private:
        struct Producer
        {
            uint64_t producer_domain = 0u;
            uint64_t subscription_ticket = 0u;
            uint32_t granted_packets = 0u;
        };

        ValueArray<Producer> producers_;
        uint64_t current_frame_token_ = 0u;
        uint64_t frame_index_ = 0u;
        uint32_t used_packets_ = 0u;
        uint64_t backpressure_events_ = 0u;
        uint64_t denied_packets_ = 0u;

        Producer *Find(uint64_t producer_domain, uint64_t subscription_ticket);
        const Producer *Find(uint64_t producer_domain, uint64_t subscription_ticket) const;
    };
}
