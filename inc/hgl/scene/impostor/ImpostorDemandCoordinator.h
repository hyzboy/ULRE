#pragma once

#include<hgl/scene/impostor/ImpostorDemand.h>
#include<hgl/scene/impostor/ImpostorFeedbackLedger.h>
#include<hgl/scene/impostor/ImpostorSourceRegistry.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene
{
    class GraphicsContext;
}

namespace hgl::scene::impostor
{
    /// G5 context-level on-demand coordinator. Owns one shared-source registry
    /// and one job manager per GraphicsContext, aggregates all active ticket
    /// subscriptions into a per-shared-source demand union and advances work
    /// once per explicit host epoch (never from a render pass frame serial).
    enum class ImpostorFeedbackChannel : uint8_t
    {
        Color = 0,
        ShadowDirection = 1,
    };

    class ImpostorDemandCoordinator final
    {
    public:
        explicit ImpostorDemandCoordinator(GraphicsContext *gc);
        ~ImpostorDemandCoordinator();

        ImpostorDemandCoordinator(const ImpostorDemandCoordinator &) = delete;
        ImpostorDemandCoordinator &operator=(const ImpostorDemandCoordinator &) = delete;

        ImpostorJobManager &GetJobManager() { return jobs_; }
        const ImpostorJobManager &GetJobManager() const { return jobs_; }
        ImpostorSourceRegistry &GetSourceRegistry() { return registry_; }
        const ImpostorSourceRegistry &GetSourceRegistry() const { return registry_; }
        const GraphicsContext *GetContext() const { return owner_; }
        ImpostorFeedbackLedger &GetFeedbackLedger() { return feedback_ledger_; }
        const ImpostorFeedbackLedger &GetFeedbackLedger() const { return feedback_ledger_; }
        void BeginFeedbackHostFrame(uint64_t host_frame_token)
        {
            if (host_frame_token != 0u)
            {
                explicit_feedback_host_token_ = host_frame_token;
                feedback_host_frame_explicit_ = true;
            }
            feedback_ledger_.BeginHostFrame(host_frame_token);
        }
        uint64_t ResolveFeedbackHostFrameToken(uint64_t fallback_token) const
        {
            return feedback_host_frame_explicit_ ? explicit_feedback_host_token_ : fallback_token;
        }

        /// Registers/reuses the normalized shared source and, for AutoGenerate,
        /// creates or reuses one context-owned on-demand job.
        uint64_t Subscribe(uint64_t producer_domain, uint64_t subscription_ticket,
                           const ImpostorSharedSourceRequest &source,
                           uint32_t layer_count,
                           ImpostorSharedSourceReason *out_reason = nullptr);
        bool Unsubscribe(uint64_t producer_domain, uint64_t subscription_ticket);
        uint32_t GetSubscriptionCount() const;
        uint64_t FindSubscriptionJob(uint64_t producer_domain, uint64_t subscription_ticket) const;
        uint64_t FindSubscriptionSharedSource(uint64_t producer_domain, uint64_t subscription_ticket) const;

        /// Applies the consumer's bounded bitmap for one ticket; the union is
        /// computed only at PumpImpostorFrame. Invalid tickets are rejected.
        bool SetSubscriptionDemand(uint64_t producer_domain, uint64_t subscription_ticket,
                                   const uint32_t *words, uint32_t layer_count);
        /// Shadow-direction feedback joins the same ticket registry and union as
        /// color demand; it gets no independent packet or work quota.
        bool SetSubscriptionChannelDemand(uint64_t producer_domain, uint64_t subscription_ticket,
                                          ImpostorFeedbackChannel channel,
                                          const uint32_t *words, uint32_t layer_count);
        bool ClearSubscriptionDemand(uint64_t producer_domain, uint64_t subscription_ticket);

        /// Explicit host tick. Same epoch is idempotent; each context is pumped
        /// at most once per epoch. Order: aggregate -> request missing ready
        /// views -> advance work budget -> expose published snapshots.
        bool PumpImpostorFrame(uint64_t host_epoch);
        uint64_t GetLastPumpedEpoch() const { return last_pumped_epoch_; }
        uint32_t GetLastRequestedViewCount() const { return last_requested_views_; }
        uint32_t GetLastAdvancedWork() const { return last_advanced_work_; }
        uint32_t GetLastUnionMissingCount() const { return last_union_missing_; }
        uint32_t GetLastShadowFeedbackSubscriptionCount() const { return last_shadow_feedback_; }
        /// Non-zero per-host-epoch work budget (default 1). 0 is rejected/resets to default.
        void SetMaxCapturesPerStep(uint32_t max_work);
        uint32_t GetMaxCapturesPerStep() const { return max_captures_per_step_; }
        static constexpr uint32_t kDefaultMaxCapturesPerStep = 1u;

        /// Stops new subscriptions/jobs without waiting for the GPU and keeps
        /// GPU-backed references until ReleaseAfterGpuQuiesce().
        void StopProducers();
        /// Releases registry/job GPU resources after the device has proven
        /// quiescence. Does not call WaitIdle.
        void ReleaseAfterGpuQuiesce();
        /// Standalone blocking shutdown: stop, wait once for GPU idle, then
        /// release. Idempotent and safe when StopProducers was already called.
        void Shutdown();
        bool IsShutdown() const { return shutdown_; }

    private:
        struct Subscription
        {
            uint64_t producer_domain = 0u;
            uint64_t ticket = 0u;
            uint64_t shared_id = 0u;
            uint64_t job_id = 0u;
            uint32_t layer_count = 0u;
            ImpostorFeedbackChannel channel = ImpostorFeedbackChannel::Color;
            bool channel_bound = false;
            uint32_t words[kImpostorDemandWordCount] = {};
        };

        struct JobUnion
        {
            uint64_t shared_id = 0u;
            uint64_t job_id = 0u;
            uint32_t layer_count = 0u;
            uint32_t words[kImpostorDemandWordCount] = {};
            uint32_t subscription_count = 0u;
        };

        GraphicsContext *owner_ = nullptr;
        ImpostorSourceRegistry registry_;
        ImpostorJobManager jobs_;
        ImpostorFeedbackLedger feedback_ledger_;
        uint64_t explicit_feedback_host_token_ = 0u;
        bool feedback_host_frame_explicit_ = false;
        ValueArray<Subscription> subscriptions_;
        uint64_t last_pumped_epoch_ = 0u;
        uint32_t last_requested_views_ = 0u;
        uint32_t last_advanced_work_ = 0u;
        uint32_t last_union_missing_ = 0u;
        uint32_t last_shadow_feedback_ = 0u;
        uint32_t max_captures_per_step_ = kDefaultMaxCapturesPerStep;
        bool shutdown_ = false;
        bool producer_stopped_ = false;
        bool released_ = false;

        Subscription *Find(uint64_t producer_domain, uint64_t subscription_ticket);
        const Subscription *Find(uint64_t producer_domain, uint64_t subscription_ticket) const;
    };
}
