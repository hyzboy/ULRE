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
    /// A valid received packet replaces only its own (source,view) state;
    /// absent packets never clear older demand. Invalid or stale rounds are
    /// rejected as a whole and leave the previous state untouched.
    class ImpostorDemandConsumer final
    {
    public:
        static constexpr uint32_t kMaxEntries = 128u;

        void Reset()
        {
            entries_.Clear();
            tombstones_.Clear();
        }

        uint32_t GetEntryCount() const { return static_cast<uint32_t>(entries_.GetCount()); }

        const ImpostorDemandState *GetEntry(uint32_t index) const
        {
            return index < static_cast<uint32_t>(entries_.GetCount()) ? &entries_[static_cast<int>(index)].state : nullptr;
        }

        const ImpostorDemandState *Find(uint64_t source_key, uint64_t view_identity) const
        {
            for (int i = 0; i < entries_.GetCount(); ++i)
            {
                const Entry &entry = entries_[i];
                if (entry.source_key == source_key && entry.view_identity == view_identity)
                    return &entry.state;
            }
            return nullptr;
        }

        bool InvalidateView(uint64_t source_key, uint64_t view_identity)
        {
            bool removed = false;
            for (int i = entries_.GetCount() - 1; i >= 0; --i)
            {
                Entry &entry = entries_[i];
                if (entry.source_key != source_key || entry.view_identity != view_identity)
                    continue;
                AddTombstone(entry.source_key, entry.view_identity,
                             entry.state.header.sequence_generation + 1u);
                entries_.Delete(i, 1);
                removed = true;
            }
            return removed;
        }

        bool InvalidateSource(uint64_t source_key)
        {
            bool removed = false;
            for (int i = entries_.GetCount() - 1; i >= 0; --i)
            {
                Entry &entry = entries_[i];
                if (entry.source_key != source_key)
                    continue;
                AddTombstone(entry.source_key, entry.view_identity,
                             entry.state.header.sequence_generation + 1u);
                entries_.Delete(i, 1);
                removed = true;
            }
            return removed;
        }

        bool ApplyRound(const ImpostorDemandPacket *packets, uint32_t packet_count)
        {
            if (packet_count == 0u)
                return true;
            if (!packets || packet_count > kImpostorDemandMaxPackets)
                return false;

            uint32_t new_entry_count = 0u;
            for (uint32_t i = 0u; i < packet_count; ++i)
            {
                const ImpostorDemandPacket &packet = packets[i];
                if (!ValidatePacket(packet))
                    return false;
                for (uint32_t j = 0u; j < i; ++j)
                    if (packets[j].header.source_key == packet.header.source_key
                     && packets[j].header.view_identity == packet.header.view_identity)
                        return false;

                const Entry *existing = FindEntry(packet.header.source_key,
                                                  packet.header.view_identity);
                if (existing)
                {
                    if (packet.header.sequence_generation
                            <= existing->state.header.sequence_generation)
                        return false;
                }
                else
                    ++new_entry_count;

                const Tombstone *tombstone = FindTombstone(packet.header.source_key,
                                                           packet.header.view_identity);
                if (tombstone
                 && packet.header.sequence_generation < tombstone->min_sequence)
                    return false;
            }
            if (static_cast<uint32_t>(entries_.GetCount()) + new_entry_count > kMaxEntries)
                return false;

            ValueArray<Entry> staged;
            staged.Reserve(entries_.GetCount() + static_cast<int>(new_entry_count));
            for (int i = 0; i < entries_.GetCount(); ++i)
                staged.Add(entries_[i]);

            ValueArray<Tombstone> staged_tombstones;
            staged_tombstones.Reserve(tombstones_.GetCount());
            for (int i = 0; i < tombstones_.GetCount(); ++i)
                staged_tombstones.Add(tombstones_[i]);

            for (uint32_t i = 0u; i < packet_count; ++i)
            {
                const ImpostorDemandPacket &packet = packets[i];
                Entry *entry = FindEntry(staged, packet.header.source_key,
                                         packet.header.view_identity);
                if (entry)
                {
                    if (entry->state.header.topology_generation != packet.header.topology_generation
                     || entry->state.header.binding_generation != packet.header.binding_generation)
                    {
                        // A moved/rebuilt source invalidates that source's older views only.
                        for (int k = staged.GetCount() - 1; k >= 0; --k)
                        {
                            Entry &other = staged[k];
                            if (other.source_key != packet.header.source_key
                             || other.view_identity == packet.header.view_identity)
                                continue;
                            if (other.state.header.topology_generation == packet.header.topology_generation
                             && other.state.header.binding_generation == packet.header.binding_generation)
                                continue;
                            AddTombstone(staged_tombstones, other.source_key,
                                         other.view_identity,
                                         other.state.header.sequence_generation + 1u);
                            staged.Delete(k, 1);
                        }
                    }
                    entry = FindEntry(staged, packet.header.source_key,
                                      packet.header.view_identity);
                    if (entry)
                        Assign(*entry, packet);
                }
                else
                {
                    for (int k = staged.GetCount() - 1; k >= 0; --k)
                    {
                        Entry &other = staged[k];
                        if (other.source_key != packet.header.source_key)
                            continue;
                        if (other.state.header.topology_generation == packet.header.topology_generation
                         && other.state.header.binding_generation == packet.header.binding_generation)
                            continue;
                        AddTombstone(staged_tombstones, other.source_key,
                                     other.view_identity,
                                     other.state.header.sequence_generation + 1u);
                        staged.Delete(k, 1);
                    }
                    Entry added{};
                    added.source_key = packet.header.source_key;
                    added.view_identity = packet.header.view_identity;
                    Assign(added, packet);
                    staged.Add(added);
                }
                for (int t = staged_tombstones.GetCount() - 1; t >= 0; --t)
                    if (staged_tombstones[t].source_key == packet.header.source_key
                     && staged_tombstones[t].view_identity == packet.header.view_identity
                     && packet.header.sequence_generation >= staged_tombstones[t].min_sequence)
                        staged_tombstones.Delete(t, 1);
            }

            entries_.Clear();
            for (int i = 0; i < staged.GetCount(); ++i)
                entries_.Add(staged[i]);
            tombstones_.Clear();
            for (int i = 0; i < staged_tombstones.GetCount(); ++i)
                tombstones_.Add(staged_tombstones[i]);
            return true;
        }

    private:
        struct Entry
        {
            uint64_t source_key = 0u;
            uint64_t view_identity = 0u;
            ImpostorDemandState state{};
        };
        struct Tombstone
        {
            uint64_t source_key = 0u;
            uint64_t view_identity = 0u;
            uint64_t min_sequence = 1u;
        };

        ValueArray<Entry> entries_;
        ValueArray<Tombstone> tombstones_;

        static bool ValidatePacket(const ImpostorDemandPacket &packet)
        {
            const ImpostorDemandHeader &h = packet.header;
            if (h.source_key == 0u || h.topology_generation == 0u
             || h.binding_generation == 0u || h.sequence_generation == 0u
             || h.view_identity == 0u || h.layer_count == 0u
             || h.layer_count > kImpostorDemandMaxLayers
             || h.requested_count > h.layer_count)
                return false;
            if (h.flags & ~kImpostorDemandFlagRequested)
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

        static void Assign(Entry &entry, const ImpostorDemandPacket &packet)
        {
            entry.source_key = packet.header.source_key;
            entry.view_identity = packet.header.view_identity;
            entry.state.header = packet.header;
            for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
                entry.state.words[w] = packet.words[w];
        }

        Entry *FindEntry(uint64_t source_key, uint64_t view_identity)
        {
            for (int i = 0; i < entries_.GetCount(); ++i)
                if (entries_[i].source_key == source_key
                 && entries_[i].view_identity == view_identity)
                    return &entries_[i];
            return nullptr;
        }

        const Entry *FindEntry(uint64_t source_key, uint64_t view_identity) const
        {
            for (int i = 0; i < entries_.GetCount(); ++i)
                if (entries_[i].source_key == source_key
                 && entries_[i].view_identity == view_identity)
                    return &entries_[i];
            return nullptr;
        }

        static Entry *FindEntry(ValueArray<Entry> &entries,
                                uint64_t source_key, uint64_t view_identity)
        {
            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].source_key == source_key
                 && entries[i].view_identity == view_identity)
                    return &entries[i];
            return nullptr;
        }

        const Tombstone *FindTombstone(uint64_t source_key, uint64_t view_identity) const
        {
            for (int i = 0; i < tombstones_.GetCount(); ++i)
                if (tombstones_[i].source_key == source_key
                 && tombstones_[i].view_identity == view_identity)
                    return &tombstones_[i];
            return nullptr;
        }

        void AddTombstone(uint64_t source_key, uint64_t view_identity, uint64_t min_sequence)
        {
            AddTombstone(tombstones_, source_key, view_identity, min_sequence);
        }

        static void AddTombstone(ValueArray<Tombstone> &tombstones,
                                 uint64_t source_key, uint64_t view_identity,
                                 uint64_t min_sequence)
        {
            for (int i = 0; i < tombstones.GetCount(); ++i)
            {
                Tombstone &existing = tombstones[i];
                if (existing.source_key == source_key && existing.view_identity == view_identity)
                {
                    if (min_sequence > existing.min_sequence)
                        existing.min_sequence = min_sequence;
                    return;
                }
            }
            Tombstone tombstone{};
            tombstone.source_key = source_key;
            tombstone.view_identity = view_identity;
            tombstone.min_sequence = min_sequence;
            tombstones.Add(tombstone);
        }
    };
}
