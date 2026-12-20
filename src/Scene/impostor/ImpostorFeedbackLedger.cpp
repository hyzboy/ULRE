#include<hgl/scene/impostor/ImpostorFeedbackLedger.h>

namespace hgl::scene::impostor
{
    ImpostorFeedbackLedger::Producer *ImpostorFeedbackLedger::Find(
        const uint64_t producer_domain, const uint64_t subscription_ticket)
    {
        for (int i = 0; i < producers_.GetCount(); ++i)
            if (producers_[i].producer_domain == producer_domain
             && producers_[i].subscription_ticket == subscription_ticket)
                return &producers_[i];
        return nullptr;
    }

    const ImpostorFeedbackLedger::Producer *ImpostorFeedbackLedger::Find(
        const uint64_t producer_domain, const uint64_t subscription_ticket) const
    {
        for (int i = 0; i < producers_.GetCount(); ++i)
            if (producers_[i].producer_domain == producer_domain
             && producers_[i].subscription_ticket == subscription_ticket)
                return &producers_[i];
        return nullptr;
    }

    void ImpostorFeedbackLedger::Clear()
    {
        producers_.Clear();
        current_frame_token_ = 0u;
        frame_index_ = 0u;
        used_packets_ = 0u;
        backpressure_events_ = 0u;
        denied_packets_ = 0u;
    }

    bool ImpostorFeedbackLedger::RegisterProducer(const uint64_t producer_domain,
                                                  const uint64_t subscription_ticket)
    {
        if (producer_domain == 0u || subscription_ticket == 0u
         || static_cast<uint32_t>(producers_.GetCount()) >= kImpostorDemandMaxActiveTickets)
            return false;
        if (Find(producer_domain, subscription_ticket))
            return true;
        Producer producer{};
        producer.producer_domain = producer_domain;
        producer.subscription_ticket = subscription_ticket;
        producers_.Add(producer);
        return true;
    }

    bool ImpostorFeedbackLedger::UnregisterProducer(const uint64_t producer_domain,
                                                    const uint64_t subscription_ticket)
    {
        for (int i = 0; i < producers_.GetCount(); ++i)
        {
            if (producers_[i].producer_domain != producer_domain
             || producers_[i].subscription_ticket != subscription_ticket)
                continue;
            // Packets already reserved for this ticket in the current host frame
            // may already be staged in the feedback buffer. Unregister removes
            // future eligibility only; it must never return granted budget to
            // other producers within the same frame.
            producers_.Delete(i, 1);
            return true;
        }
        return false;
    }

    bool ImpostorFeedbackLedger::HasProducer(const uint64_t producer_domain,
                                             const uint64_t subscription_ticket) const
    {
        return Find(producer_domain, subscription_ticket) != nullptr;
    }

    uint32_t ImpostorFeedbackLedger::GetProducerCount() const
    {
        return static_cast<uint32_t>(producers_.GetCount());
    }

    void ImpostorFeedbackLedger::BeginHostFrame(const uint64_t host_frame_token)
    {
        if (host_frame_token == 0u || host_frame_token == current_frame_token_)
            return;
        current_frame_token_ = host_frame_token;
        ++frame_index_;
        used_packets_ = 0u;
        for (int i = 0; i < producers_.GetCount(); ++i)
            producers_[i].granted_packets = 0u;
    }

    uint32_t ImpostorFeedbackLedger::Reserve(const uint64_t host_frame_token,
                                             const uint64_t producer_domain,
                                             const uint64_t subscription_ticket,
                                             const uint32_t requested_packets)
    {
        if (requested_packets == 0u)
            return 0u;
        if (host_frame_token == 0u || host_frame_token != current_frame_token_)
        {
            ++backpressure_events_;
            denied_packets_ += requested_packets;
            return 0u;
        }

        Producer *producer = Find(producer_domain, subscription_ticket);
        if (!producer)
        {
            ++backpressure_events_;
            denied_packets_ += requested_packets;
            return 0u;
        }

        const uint32_t producer_count = static_cast<uint32_t>(producers_.GetCount());
        const uint32_t base = kMaxPacketsPerFrame / producer_count;
        const uint32_t extra = kMaxPacketsPerFrame % producer_count;
        const uint32_t index = static_cast<uint32_t>(
            producer - producers_.GetData());
        const uint32_t rotation = producer_count > 0u
            ? static_cast<uint32_t>(frame_index_ % producer_count) : 0u;
        const uint32_t fair_pos = (index + producer_count - rotation) % producer_count;
        const uint32_t fair_cap = base + (fair_pos < extra ? 1u : 0u);
        const uint32_t fair_remaining = fair_cap > producer->granted_packets
            ? fair_cap - producer->granted_packets : 0u;
        const uint32_t global_remaining = used_packets_ < kMaxPacketsPerFrame
            ? kMaxPacketsPerFrame - used_packets_ : 0u;
        uint32_t grant = requested_packets;
        if (grant > fair_remaining)
            grant = fair_remaining;
        if (grant > global_remaining)
            grant = global_remaining;

        producer->granted_packets += grant;
        used_packets_ += grant;
        if (grant < requested_packets)
        {
            ++backpressure_events_;
            denied_packets_ += requested_packets - grant;
        }
        return grant;
    }
}
