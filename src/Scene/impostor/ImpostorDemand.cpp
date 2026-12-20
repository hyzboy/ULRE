#include<hgl/scene/impostor/ImpostorDemand.h>
#include<hgl/sync/Mutex.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::impostor
{
    uint64_t AllocateImpostorDemandProducerDomain()
    {
        static Mutex mutex;
        static uint64_t next_domain = 0u;
        MutexLock lock(&mutex);
        ++next_domain;
        if (next_domain == 0u)
            ++next_domain;
        return next_domain;
    }

    uint64_t AllocateImpostorDemandSubscriptionTicket()
    {
        static Mutex mutex;
        static uint64_t next_ticket = 0u;
        MutexLock lock(&mutex);
        ++next_ticket;
        if (next_ticket == 0u)
            ++next_ticket;
        return next_ticket;
    }

    struct ImpostorDemandTicketRegistry::Impl
    {
        struct Entry
        {
            ImpostorDemandSubscriptionKey key{};
            uint64_t ticket = 0u;
            uint64_t sequence = 0u;
        };

        uint64_t producer_domain = 0u;
        ValueArray<Entry> entries;

        Entry *FindEntry(const uint64_t ticket)
        {
            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].ticket == ticket)
                    return &entries[i];
            return nullptr;
        }

        const Entry *FindEntry(const uint64_t ticket) const
        {
            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].ticket == ticket)
                    return &entries[i];
            return nullptr;
        }
    };

    ImpostorDemandTicketRegistry::ImpostorDemandTicketRegistry(uint64_t producer_domain)
        : impl_(new Impl())
    {
        impl_->producer_domain = producer_domain != 0u
            ? producer_domain : AllocateImpostorDemandProducerDomain();
    }

    ImpostorDemandTicketRegistry::~ImpostorDemandTicketRegistry() = default;

    uint64_t ImpostorDemandTicketRegistry::GetProducerDomain() const
    {
        return static_cast<const Impl *>(impl_)->producer_domain;
    }

    uint64_t ImpostorDemandTicketRegistry::GetOrCreate(const ImpostorDemandSubscriptionKey &key)
    {
        if (key.source_id == 0u || key.world_identity == 0u || key.entity_identity == 0u
         || key.observer_identity == 0u || key.topology_generation == 0u
         || key.binding_generation == 0u || key.layer_count == 0u
         || key.layer_count > kImpostorDemandMaxLayers)
            return 0u;
        for (int i = 0; i < impl_->entries.GetCount(); ++i)
            if (impl_->entries[i].key == key)
                return impl_->entries[i].ticket;
        if (static_cast<uint32_t>(impl_->entries.GetCount()) >= kImpostorDemandMaxActiveTickets)
            return 0u;
        const uint64_t ticket = AllocateImpostorDemandSubscriptionTicket();
        if (ticket == 0u)
            return 0u;
        Impl::Entry entry{};
        entry.key = key;
        entry.ticket = ticket;
        entry.sequence = 0u;
        impl_->entries.Add(entry);
        return ticket;
    }

    bool ImpostorDemandTicketRegistry::Release(const uint64_t ticket)
    {
        if (ticket == 0u)
            return false;
        for (int i = 0; i < impl_->entries.GetCount(); ++i)
        {
            if (impl_->entries[i].ticket != ticket)
                continue;
            impl_->entries.Delete(i, 1);
            return true;
        }
        return false;
    }

    bool ImpostorDemandTicketRegistry::NextSequence(const uint64_t ticket, uint64_t &out_sequence)
    {
        out_sequence = 0u;
        Impl::Entry *entry = impl_->FindEntry(ticket);
        if (!entry)
            return false;
        ++entry->sequence;
        if (entry->sequence == 0u)
            ++entry->sequence;
        out_sequence = entry->sequence;
        return true;
    }

    bool ImpostorDemandTicketRegistry::Find(const uint64_t ticket,
                                            ImpostorDemandSubscriptionKey &out_key,
                                            uint64_t *out_sequence) const
    {
        out_key = ImpostorDemandSubscriptionKey{};
        if (out_sequence)
            *out_sequence = 0u;
        const Impl *impl = impl_;
        const Impl::Entry *entry = impl->FindEntry(ticket);
        if (!entry)
            return false;
        out_key = entry->key;
        if (out_sequence)
            *out_sequence = entry->sequence;
        return true;
    }

    bool ImpostorDemandTicketRegistry::MakeSubscription(const uint64_t ticket,
                                                        ImpostorDemandSubscription &out) const
    {
        out = ImpostorDemandSubscription{};
        const Impl *impl = impl_;
        const Impl::Entry *entry = impl->FindEntry(ticket);
        if (!entry)
            return false;
        out.producer_domain = impl->producer_domain;
        out.subscription_ticket = entry->ticket;
        out.source_id = entry->key.source_id;
        out.topology_generation = entry->key.topology_generation;
        out.binding_generation = entry->key.binding_generation;
        out.view_identity = entry->key.observer_identity;
        out.layer_count = entry->key.layer_count;
        return true;
    }

    uint32_t ImpostorDemandTicketRegistry::GetActiveCount() const
    {
        return static_cast<uint32_t>(static_cast<const Impl *>(impl_)->entries.GetCount());
    }

    void ImpostorDemandTicketRegistry::Clear()
    {
        impl_->entries.Clear();
    }
}
