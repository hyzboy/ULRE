#pragma once

#include<hgl/scene/impostor/ImpostorDemand.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::impostor
{
    struct ImpostorDemandState
    {
        ImpostorDemandHeader header{};
        uint32_t words[kImpostorDemandWordCount] = {};

        bool IsRequested(uint32_t layer) const
        {
            if (layer >= kImpostorDemandMaxLayers)
                return false;
            return (words[layer >> 5u] & (1u << (layer & 31u))) != 0u;
        }
    };

    /// Per-consumer transactional view of completed demand feedback rounds.
    /// Subscriptions are keyed by (producer_domain, subscription_ticket).
    /// Missing packets preserve the active subscription's old bitmap; explicit
    /// zero packets clear only that ticket. Unknown, canceled or mismatched
    /// tickets reject the entire round without partial updates.
    class ImpostorDemandConsumer final
    {
    public:
        static constexpr uint32_t kMaxEntries = 128u;
        static constexpr uint32_t kMaxRetired = 256u;

        void Reset()
        {
            entries_.Clear();
            retired_.Clear();
        }

        uint32_t GetEntryCount() const { return static_cast<uint32_t>(entries_.GetCount()); }
        uint32_t GetRetiredCount() const { return static_cast<uint32_t>(retired_.GetCount()); }

        const ImpostorDemandState *GetEntry(uint32_t index) const
        {
            return index < static_cast<uint32_t>(entries_.GetCount())
                ? &entries_[static_cast<int>(index)].state : nullptr;
        }

        bool RegisterSubscription(const ImpostorDemandSubscription &subscription)
        {
            if (subscription.producer_domain == 0u || subscription.subscription_ticket == 0u
             || subscription.source_id == 0u || subscription.topology_generation == 0u
             || subscription.binding_generation == 0u || subscription.view_identity == 0u
             || subscription.layer_count == 0u
             || subscription.layer_count > kImpostorDemandMaxLayers)
                return false;
            if (FindEntry(subscription.producer_domain, subscription.subscription_ticket)
             || IsRetired(subscription.producer_domain, subscription.subscription_ticket))
                return false;
            if (static_cast<uint32_t>(entries_.GetCount()) >= kMaxEntries)
                return false;
            Entry entry{};
            entry.subscription = subscription;
            entry.state.header.subscription_ticket = subscription.subscription_ticket;
            entry.state.header.producer_domain = subscription.producer_domain;
            entry.state.header.topology_generation = subscription.topology_generation;
            entry.state.header.binding_generation = subscription.binding_generation;
            entry.state.header.view_identity = subscription.view_identity;
            entry.state.header.layer_count = subscription.layer_count;
            entry.state.header.flags =
                kImpostorDemandWireVersion << kImpostorDemandWireVersionShift;
            entries_.Add(entry);
            return true;
        }

        bool UnregisterSubscription(uint64_t producer_domain, uint64_t subscription_ticket)
        {
            for (int i = entries_.GetCount() - 1; i >= 0; --i)
            {
                const Entry &entry = entries_[i];
                if (entry.subscription.producer_domain != producer_domain
                 || entry.subscription.subscription_ticket != subscription_ticket)
                    continue;
                AddRetired(producer_domain, subscription_ticket);
                entries_.Delete(i, 1);
                return true;
            }
            return false;
        }

        uint32_t UnregisterSource(uint64_t producer_domain, uint64_t source_id)
        {
            uint32_t removed = 0u;
            for (int i = entries_.GetCount() - 1; i >= 0; --i)
            {
                const Entry &entry = entries_[i];
                if (entry.subscription.producer_domain != producer_domain
                 || entry.subscription.source_id != source_id)
                    continue;
                AddRetired(producer_domain, entry.subscription.subscription_ticket);
                entries_.Delete(i, 1);
                ++removed;
            }
            return removed;
        }

        bool IsActive(uint64_t producer_domain, uint64_t subscription_ticket) const
        {
            return FindEntry(producer_domain, subscription_ticket) != nullptr;
        }

        bool IsRetired(uint64_t producer_domain, uint64_t subscription_ticket) const
        {
            for (int i = 0; i < retired_.GetCount(); ++i)
                if (retired_[i].producer_domain == producer_domain
                 && retired_[i].subscription_ticket == subscription_ticket)
                    return true;
            return false;
        }

        const ImpostorDemandState *Find(uint64_t producer_domain,
                                        uint64_t subscription_ticket) const
        {
            const Entry *entry = FindEntry(producer_domain, subscription_ticket);
            return entry ? &entry->state : nullptr;
        }

        bool ApplyRound(const ImpostorDemandPacket *packets, uint32_t packet_count)
        {
            if (packet_count == 0u)
                return true;
            if (!packets || packet_count > kImpostorDemandMaxPackets)
                return false;

            for (uint32_t i = 0u; i < packet_count; ++i)
            {
                const ImpostorDemandPacket &packet = packets[i];
                if (!ValidatePacket(packet))
                    return false;
                for (uint32_t j = 0u; j < i; ++j)
                    if (packets[j].header.producer_domain == packet.header.producer_domain
                     && packets[j].header.subscription_ticket == packet.header.subscription_ticket)
                        return false;

                const Entry *entry = FindEntry(packet.header.producer_domain,
                                               packet.header.subscription_ticket);
                if (!entry)
                    return false;
                const ImpostorDemandSubscription &subscription = entry->subscription;
                if (packet.header.topology_generation != subscription.topology_generation
                 || packet.header.binding_generation != subscription.binding_generation
                 || packet.header.view_identity != subscription.view_identity
                 || packet.header.layer_count != subscription.layer_count)
                    return false;
                if (packet.header.sequence_generation <= entry->last_sequence)
                    return false;
            }

            for (uint32_t i = 0u; i < packet_count; ++i)
            {
                const ImpostorDemandPacket &packet = packets[i];
                Entry *entry = FindEntry(packet.header.producer_domain,
                                         packet.header.subscription_ticket);
                if (!entry)
                    return false;
                entry->state.header = packet.header;
                for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
                    entry->state.words[w] = packet.words[w];
                entry->last_sequence = packet.header.sequence_generation;
            }
            return true;
        }

    private:
        struct Entry
        {
            ImpostorDemandSubscription subscription{};
            ImpostorDemandState state{};
            uint64_t last_sequence = 0u;
        };
        struct Retired
        {
            uint64_t producer_domain = 0u;
            uint64_t subscription_ticket = 0u;
        };

        ValueArray<Entry> entries_;
        ValueArray<Retired> retired_;

        static bool ValidatePacket(const ImpostorDemandPacket &packet)
        {
            const ImpostorDemandHeader &h = packet.header;
            if (h.subscription_ticket == 0u || h.producer_domain == 0u
             || h.topology_generation == 0u || h.binding_generation == 0u
             || h.sequence_generation == 0u || h.view_identity == 0u
             || h.layer_count == 0u || h.layer_count > kImpostorDemandMaxLayers
             || h.requested_count > h.layer_count)
                return false;
            if ((h.flags & ~kImpostorDemandFlagAllowedMask) != 0u)
                return false;
            if (((h.flags >> kImpostorDemandWireVersionShift)
                    & kImpostorDemandWireVersionMask) != kImpostorDemandWireVersion)
                return false;
            if (h.reserved != 0u)
                return false;
            if ((h.flags & kImpostorDemandFlagRequested) != 0u
             && h.requested_count == 0u)
                return false;
            if ((h.flags & kImpostorDemandFlagRequested) == 0u
             && h.requested_count != 0u)
                return false;
            uint32_t bits = 0u;
            for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
            {
                uint32_t word = packet.words[w];
                while (word)
                {
                    word &= word - 1u;
                    ++bits;
                }
                if (w == (h.layer_count - 1u) >> 5u)
                {
                    const uint32_t valid_bits = ((h.layer_count - 1u) & 31u) + 1u;
                    if (valid_bits < 32u
                     && (packet.words[w] & ~((1u << valid_bits) - 1u)) != 0u)
                        return false;
                }
                else if (w > (h.layer_count - 1u) >> 5u && packet.words[w] != 0u)
                    return false;
            }
            return bits == h.requested_count;
        }

        Entry *FindEntry(uint64_t producer_domain, uint64_t subscription_ticket)
        {
            for (int i = 0; i < entries_.GetCount(); ++i)
                if (entries_[i].subscription.producer_domain == producer_domain
                 && entries_[i].subscription.subscription_ticket == subscription_ticket)
                    return &entries_[i];
            return nullptr;
        }

        const Entry *FindEntry(uint64_t producer_domain, uint64_t subscription_ticket) const
        {
            for (int i = 0; i < entries_.GetCount(); ++i)
                if (entries_[i].subscription.producer_domain == producer_domain
                 && entries_[i].subscription.subscription_ticket == subscription_ticket)
                    return &entries_[i];
            return nullptr;
        }

        void AddRetired(uint64_t producer_domain, uint64_t subscription_ticket)
        {
            if (retired_.GetCount() >= static_cast<int>(kMaxRetired))
                retired_.Delete(0, 1);
            Retired r{};
            r.producer_domain = producer_domain;
            r.subscription_ticket = subscription_ticket;
            retired_.Add(r);
        }
    };
}
