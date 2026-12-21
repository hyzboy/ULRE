#include<hgl/scene/impostor/ImpostorDemandCoordinator.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorJob.h>

namespace hgl::scene::impostor
{
    ImpostorDemandCoordinator::ImpostorDemandCoordinator(GraphicsContext *gc)
        : owner_(gc), registry_(gc), jobs_(gc)
    {
        jobs_.SetMaxCapturesPerStep(max_captures_per_step_);
    }

    void ImpostorDemandCoordinator::SetMaxCapturesPerStep(const uint32_t max_work)
    {
        max_captures_per_step_ = max_work == 0u ? kDefaultMaxCapturesPerStep : max_work;
        jobs_.SetMaxCapturesPerStep(max_captures_per_step_);
    }

    ImpostorDemandCoordinator::~ImpostorDemandCoordinator()
    {
        // If StopProducers+ReleaseAfterGpuQuiesce already ran, released_ is
        // true and this is a no-op (no second WaitIdle).
        Shutdown();
    }

    ImpostorDemandCoordinator::Subscription *ImpostorDemandCoordinator::Find(
        const uint64_t producer_domain, const uint64_t subscription_ticket)
    {
        for (int i = 0; i < subscriptions_.GetCount(); ++i)
            if (subscriptions_[i].producer_domain == producer_domain
             && subscriptions_[i].ticket == subscription_ticket)
                return &subscriptions_[i];
        return nullptr;
    }

    const ImpostorDemandCoordinator::Subscription *ImpostorDemandCoordinator::Find(
        const uint64_t producer_domain, const uint64_t subscription_ticket) const
    {
        for (int i = 0; i < subscriptions_.GetCount(); ++i)
            if (subscriptions_[i].producer_domain == producer_domain
             && subscriptions_[i].ticket == subscription_ticket)
                return &subscriptions_[i];
        return nullptr;
    }

    uint64_t ImpostorDemandCoordinator::Subscribe(
        const uint64_t producer_domain, const uint64_t subscription_ticket,
        const ImpostorSharedSourceRequest &source, const uint32_t layer_count,
        ImpostorSharedSourceReason *out_reason)
    {
        if (shutdown_ || !owner_ || producer_domain == 0u || subscription_ticket == 0u
         || layer_count == 0u || layer_count > kImpostorDemandMaxLayers)
        {
            if (out_reason)
                *out_reason = ImpostorSharedSourceReason::InvalidOwner;
            return 0u;
        }
        if (Subscription *existing = Find(producer_domain, subscription_ticket))
        {
            // Reusing an existing ticket is allowed only for the exact same
            // normalized source and layer count. A conflicting source/layer
            // request must be refused instead of silently aliasing another
            // producer's shared source/job.
            if (existing->layer_count != layer_count
             || !registry_.MatchesRequest(existing->shared_id, source))
            {
                if (out_reason)
                    *out_reason = ImpostorSharedSourceReason::SubscriptionConflict;
                return 0u;
            }
            if (out_reason)
                *out_reason = ImpostorSharedSourceReason::None;
            return existing->shared_id;
        }
        if (static_cast<uint32_t>(subscriptions_.GetCount()) >= kImpostorDemandMaxActiveTickets)
        {
            if (out_reason)
                *out_reason = ImpostorSharedSourceReason::UnsupportedKind;
            return 0u;
        }
        ImpostorSharedSourceReason reason = ImpostorSharedSourceReason::None;
        const uint64_t shared_id = registry_.FindOrRegister(source, &reason);
        if (shared_id == 0u)
        {
            if (out_reason)
                *out_reason = reason;
            return 0u;
        }
        uint64_t job_id = 0u;
        if (source.kind == ImpostorSharedSourceKind::AutoGenerate)
        {
            ImpostorJobRequest request = source.generate;
            request.spec.strategy = ImpostorGenerationStrategy::OnDemand;
            ImpostorStatusReason job_reason = ImpostorStatusReason::None;
            job_id = jobs_.FindOrSubmitOnDemand(request, &job_reason);
            if (job_id == 0u)
            {
                if (out_reason)
                    *out_reason = ImpostorSharedSourceReason::InvalidGenerateRequest;
                return 0u;
            }
        }
        else
        {
            if (out_reason)
                *out_reason = ImpostorSharedSourceReason::UnsupportedKind;
            return 0u;
        }
        Subscription subscription{};
        subscription.producer_domain = producer_domain;
        subscription.ticket = subscription_ticket;
        subscription.shared_id = shared_id;
        subscription.job_id = job_id;
        subscription.layer_count = layer_count;
        subscriptions_.Add(subscription);
        if (out_reason)
            *out_reason = ImpostorSharedSourceReason::None;
        return shared_id;
    }

    bool ImpostorDemandCoordinator::Unsubscribe(const uint64_t producer_domain,
                                                 const uint64_t subscription_ticket)
    {
        for (int i = 0; i < subscriptions_.GetCount(); ++i)
        {
            if (subscriptions_[i].producer_domain != producer_domain
             || subscriptions_[i].ticket != subscription_ticket)
                continue;
            const uint64_t job_id = subscriptions_[i].job_id;
            subscriptions_.Delete(i, 1);

            uint32_t union_words[kImpostorDemandWordCount] = {};
            uint32_t union_layers = 0u;
            for (int j = 0; j < subscriptions_.GetCount(); ++j)
            {
                if (subscriptions_[j].job_id != job_id)
                    continue;
                if (subscriptions_[j].layer_count > union_layers)
                    union_layers = subscriptions_[j].layer_count;
                for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
                    union_words[w] |= subscriptions_[j].words[w];
            }
            // CancelQueuedViews is only valid when either this coordinator is
            // the job's sole subscriber (no remaining tickets -> keep nothing)
            // or the keep set below covers every remaining ticket sharing the
            // job (color, shadow and sibling batch demands alike). Removing
            // one ticket never cancels the shared job itself.
            ValueArray<uint32_t> keep_layers;
            for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
            {
                uint32_t bits = union_words[w];
                for (uint32_t bit = 0u; bit < 32u && bits != 0u; ++bit)
                {
                    if ((bits & (1u << bit)) == 0u)
                        continue;
                    const uint32_t layer = w * 32u + bit;
                    if (layer < union_layers)
                        keep_layers.Add(layer);
                }
            }
            if (job_id != 0u)
                jobs_.CancelQueuedViews(job_id,
                                        keep_layers.GetCount() > 0
                                            ? keep_layers.GetData() : nullptr,
                                        static_cast<uint32_t>(keep_layers.GetCount()));
            return true;
        }
        return false;
    }

    uint32_t ImpostorDemandCoordinator::GetSubscriptionCount() const
    {
        return static_cast<uint32_t>(subscriptions_.GetCount());
    }

    uint64_t ImpostorDemandCoordinator::FindSubscriptionJob(
        const uint64_t producer_domain, const uint64_t subscription_ticket) const
    {
        const Subscription *subscription = Find(producer_domain, subscription_ticket);
        return subscription ? subscription->job_id : 0u;
    }

    uint64_t ImpostorDemandCoordinator::FindSubscriptionSharedSource(
        const uint64_t producer_domain, const uint64_t subscription_ticket) const
    {
        const Subscription *subscription = Find(producer_domain, subscription_ticket);
        return subscription ? subscription->shared_id : 0u;
    }

    bool ImpostorDemandCoordinator::SetSubscriptionDemand(
        const uint64_t producer_domain, const uint64_t subscription_ticket,
        const uint32_t *words, const uint32_t layer_count)
    {
        return SetSubscriptionChannelDemand(producer_domain, subscription_ticket,
                                            ImpostorFeedbackChannel::Color, words, layer_count);
    }

    bool ImpostorDemandCoordinator::SetSubscriptionChannelDemand(
        const uint64_t producer_domain, const uint64_t subscription_ticket,
        const ImpostorFeedbackChannel channel, const uint32_t *words, const uint32_t layer_count)
    {
        if (shutdown_ || !words || layer_count == 0u
         || layer_count > kImpostorDemandMaxLayers
         || (channel != ImpostorFeedbackChannel::Color
          && channel != ImpostorFeedbackChannel::ShadowDirection))
            return false;
        Subscription *subscription = Find(producer_domain, subscription_ticket);
        if (!subscription)
            return false;
        // A ticket's channel is immutable. Color and shadow producers each own
        // their ticket and join the shared union/budget without overwriting one
        // another's demand.
        if (subscription->channel_bound && subscription->channel != channel)
            return false;
        subscription->channel = channel;
        subscription->channel_bound = true;
        if (layer_count < subscription->layer_count)
            subscription->layer_count = layer_count;
        const uint32_t valid_count = subscription->layer_count;
        for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
        {
            const uint32_t first_bit = w * 32u;
            if (first_bit >= valid_count)
            {
                subscription->words[w] = 0u;
                continue;
            }
            const uint32_t bits = valid_count - first_bit >= 32u
                ? 32u : valid_count - first_bit;
            const uint32_t mask = bits == 32u ? 0xFFFFFFFFu : ((1u << bits) - 1u);
            subscription->words[w] = words[w] & mask;
        }
        return true;
    }

    bool ImpostorDemandCoordinator::ClearSubscriptionDemand(
        const uint64_t producer_domain, const uint64_t subscription_ticket)
    {
        Subscription *subscription = Find(producer_domain, subscription_ticket);
        if (!subscription)
            return false;
        for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
            subscription->words[w] = 0u;
        return true;
    }

    bool ImpostorDemandCoordinator::PumpImpostorFrame(const uint64_t host_epoch)
    {
        last_requested_views_ = 0u;
        last_advanced_work_ = 0u;
        last_union_missing_ = 0u;
        last_shadow_feedback_ = 0u;
        if (shutdown_ || !owner_ || host_epoch == 0u || host_epoch == last_pumped_epoch_)
            return false;
        last_pumped_epoch_ = host_epoch;
        // The explicit host epoch is also the context's feedback host frame.
        feedback_ledger_.BeginHostFrame(host_epoch);

        ValueArray<JobUnion> unions;
        for (int i = 0; i < subscriptions_.GetCount(); ++i)
        {
            const Subscription &subscription = subscriptions_[i];
            if (subscription.channel == ImpostorFeedbackChannel::ShadowDirection)
            {
                bool any = false;
                for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
                    any = any || subscription.words[w] != 0u;
                if (any)
                    ++last_shadow_feedback_;
            }
            int union_index = -1;
            for (int u = 0; u < unions.GetCount(); ++u)
                if (unions[u].shared_id == subscription.shared_id
                 && unions[u].job_id == subscription.job_id)
                {
                    union_index = u;
                    break;
                }
            if (union_index < 0)
            {
                JobUnion added{};
                added.shared_id = subscription.shared_id;
                added.job_id = subscription.job_id;
                unions.Add(added);
                union_index = unions.GetCount() - 1;
            }
            JobUnion &job_union = unions[union_index];
            ++job_union.subscription_count;
            if (subscription.layer_count > job_union.layer_count)
                job_union.layer_count = subscription.layer_count;
            for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
                job_union.words[w] |= subscription.words[w];
        }

        for (int u = 0; u < unions.GetCount(); ++u)
        {
            JobUnion &job_union = unions[u];
            SharedPtr<ImpostorSnapshot> snapshot = jobs_.AcquireJobSnapshot(job_union.job_id);
            for (uint32_t w = 0u; w < kImpostorDemandWordCount; ++w)
            {
                uint32_t missing = job_union.words[w];
                for (uint32_t bit = 0u; bit < 32u && missing != 0u; ++bit)
                {
                    if ((missing & (1u << bit)) == 0u)
                        continue;
                    const uint32_t layer = w * 32u + bit;
                    if (layer >= job_union.layer_count)
                        continue;
                    const bool ready = snapshot && snapshot->IsValid()
                        && snapshot->IsViewReady(layer);
                    if (ready)
                        continue;
                    if (jobs_.RequestView(job_union.job_id, layer))
                    {
                        ++last_requested_views_;
                        ++last_union_missing_;
                    }
                }
            }
        }
        last_advanced_work_ = jobs_.StepIncremental();
        for (int u = 0; u < unions.GetCount(); ++u)
        {
            SharedPtr<ImpostorSnapshot> published =
                jobs_.AcquireJobSnapshot(unions[u].job_id);
            if (published && published->IsValid())
                registry_.PublishSnapshot(unions[u].shared_id, published);
        }
        return true;
    }

    void ImpostorDemandCoordinator::StopProducers()
    {
        if (producer_stopped_)
            return;
        producer_stopped_ = true;
        shutdown_ = true;
        subscriptions_.Clear();
        jobs_.StopProducers();
    }

    void ImpostorDemandCoordinator::ReleaseAfterGpuQuiesce()
    {
        if (released_)
            return;
        producer_stopped_ = true;
        shutdown_ = true;
        subscriptions_.Clear();
        jobs_.ReleaseAfterGpuQuiesce();
        registry_.Clear();
        feedback_ledger_.Clear();
        released_ = true;
    }

    void ImpostorDemandCoordinator::Shutdown()
    {
        if (released_)
            return;
        // Standalone path: stop, wait once through the job manager, then release.
        shutdown_ = true;
        producer_stopped_ = true;
        subscriptions_.Clear();
        jobs_.Shutdown();
        registry_.Clear();
        feedback_ledger_.Clear();
        released_ = true;
    }
}
