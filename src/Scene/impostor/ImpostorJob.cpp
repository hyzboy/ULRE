#include<hgl/scene/impostor/ImpostorJob.h>

#include<hgl/scene/impostor/ImpostorBillboard.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKTextureCreateInfo.h>
#include<hgl/render/vulkan/VKTextureOwner.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/RectScope.h>
#include<hgl/sync/Mutex.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/math/NumericValidity.h>
#include<hgl/log/Log.h>

DEFINE_LOGGER_MODULE(ImpostorJob)
USE_MODULE_LOGGER(ImpostorJob)

namespace hgl::scene::impostor
{
    namespace
    {
        struct LiveStorageEntry
        {
            const void *key = nullptr;
            uint64_t bytes = 0u;
        };

        struct LiveStorageLedger
        {
            Mutex mutex;
            ValueArray<LiveStorageEntry> entries;
        };

        LiveStorageLedger &GetLiveStorageLedger()
        {
            static LiveStorageLedger ledger;
            return ledger;
        }

        void RegisterLiveStorage(const void *key)
        {
            LiveStorageLedger &ledger = GetLiveStorageLedger();
            MutexLock lock(&ledger.mutex);
            for (int i = 0; i < ledger.entries.GetCount(); ++i)
                if (ledger.entries[i].key == key)
                    return;
            LiveStorageEntry entry;
            entry.key = key;
            ledger.entries.Add(entry);
        }

        void UpdateLiveStorageBytes(const void *key, const uint64_t bytes)
        {
            LiveStorageLedger &ledger = GetLiveStorageLedger();
            MutexLock lock(&ledger.mutex);
            for (int i = 0; i < ledger.entries.GetCount(); ++i)
                if (ledger.entries[i].key == key)
                {
                    ledger.entries[i].bytes = bytes;
                    return;
                }
        }

        void UnregisterLiveStorage(const void *key)
        {
            LiveStorageLedger &ledger = GetLiveStorageLedger();
            MutexLock lock(&ledger.mutex);
            const int count = ledger.entries.GetCount();
            for (int i = 0; i < count; ++i)
                if (ledger.entries[i].key == key)
                {
                    if (i != count - 1)
                        ledger.entries[i] = ledger.entries[count - 1];
                    ledger.entries.Resize(count - 1);
                    return;
                }
        }

        uint64_t TotalLiveStorageBytes()
        {
            LiveStorageLedger &ledger = GetLiveStorageLedger();
            MutexLock lock(&ledger.mutex);
            uint64_t total = 0u;
            for (int i = 0; i < ledger.entries.GetCount(); ++i)
                total += ledger.entries[i].bytes;
            return total;
        }

        uint64_t StorageFormatBytesPerPixel(const VkFormat format)
        {
            if (format == PF_RGB5A1) return 2ull;
            if (format == PF_R8UN) return 1ull;
            return 4ull;
        }
    }

    struct ImpostorSnapshotStorage
    {
        scene::TextureManager *owner = nullptr;
        ::hgl::render::vulkan::Texture2DArray *channels[kImpostorChannelCount] = {};

        ImpostorSnapshotStorage()
        {
            RegisterLiveStorage(this);
        }

        void RefreshResidentBytes()
        {
            uint64_t bytes = 0u;
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
            {
                if (!channels[i])
                    continue;
                const uint32_t w = channels[i]->GetWidth();
                const uint32_t h = channels[i]->GetHeight();
                const uint32_t layers = channels[i]->GetLayer();
                const uint32_t mips = channels[i]->GetMipLevel();
                const uint64_t bpp = StorageFormatBytesPerPixel(channels[i]->GetFormat());
                uint64_t mip_texels = 0ull;
                for (uint32_t m = 0u; m < mips; ++m)
                {
                    const uint32_t mw = (w >> m) > 1u ? (w >> m) : 1u;
                    const uint32_t mh = (h >> m) > 1u ? (h >> m) : 1u;
                    mip_texels += static_cast<uint64_t>(mw) * mh;
                }
                bytes += mip_texels * layers * bpp;
            }
            UpdateLiveStorageBytes(this, bytes);
        }

        ~ImpostorSnapshotStorage()
        {
            UnregisterLiveStorage(this);
            if (!owner)
                return;
            ::hgl::render::vulkan::TextureOwner *texture_owner = owner;
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
                if (channels[i])
                {
                    texture_owner->DestroyOwnedTexture(channels[i]);
                    channels[i] = nullptr;
                }
        }
    };

    ImpostorSnapshot::~ImpostorSnapshot()
    {
        if (borrowed_channels)
        {
            ::hgl::render::vulkan::TextureOwner *texture_owner = owner;
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
            {
                if (owned_channels[i] && channels[i] && texture_owner)
                    texture_owner->DestroyOwnedTexture(channels[i]);
                channels[i] = nullptr;
                channel_shares[i] = ResourceHolderShare<TextureAssetTag>();
            }
        }
        if (!borrowed_channels && !storage && owner)
        {
            ::hgl::render::vulkan::TextureOwner *texture_owner = owner;
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
                if (channels[i])
                    texture_owner->DestroyOwnedTexture(channels[i]);
        }
        for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
            channels[i] = nullptr;
    }

    bool ImpostorSnapshot::HasChannel(const ImpostorChannel channel) const
    {
        const uint32_t index = static_cast<uint32_t>(channel);
        return index < kImpostorChannelCount && channels[index] != nullptr;
    }

    bool ImpostorSnapshot::IsViewReady(const uint32_t layer) const
    {
        const int view_count = layout.views.GetCount();
        if (layer >= static_cast<uint32_t>(view_count))
            return false;
        if (view_states.IsEmpty())
            return true;
        return static_cast<int>(layer) < view_states.GetCount()
            && view_states[static_cast<int>(layer)] == ImpostorViewState::Ready;
    }

    uint32_t ImpostorSnapshot::GetReadyViewCount() const
    {
        const int view_count = layout.views.GetCount();
        if (view_count <= 0)
            return 0u;
        if (view_states.IsEmpty())
            return static_cast<uint32_t>(view_count);
        uint32_t count = 0u;
        for (int i = 0; i < view_states.GetCount(); ++i)
            if (view_states[i] == ImpostorViewState::Ready)
                ++count;
        return count;
    }

    ::hgl::render::vulkan::Texture2DArray *ImpostorSnapshot::GetChannelTexture(const ImpostorChannel channel) const
    {
        const uint32_t index = static_cast<uint32_t>(channel);
        return index < kImpostorChannelCount ? channels[index] : nullptr;
    }

    namespace
    {
        constexpr uint64_t kDefaultTotalBudgetBytes = 256ull * 1024ull * 1024ull;
        constexpr uint32_t kDefaultMaxActiveJobs = 4u;
        constexpr uint32_t kMaxViewsPerStep = 64u;

        VkFormat SnapshotOutputFormat(const ImpostorOutputFormat format)
        {
            switch (format)
            {
            case ImpostorOutputFormat::RGB5A1: return PF_RGB5A1;
            case ImpostorOutputFormat::R8UN: return PF_R8UN;
            default: return PF_RGBA8UN;
            }
        }

        bool IsValidChannelFormat(const ImpostorChannel channel, const ImpostorOutputFormat format, const uint32_t width)
        {
            if (format == ImpostorOutputFormat::RGBA8UN)
                return true;
            if (format == ImpostorOutputFormat::RGB5A1)
                return (width & 1u) == 0u;
            if (format == ImpostorOutputFormat::R8UN)
                return channel == ImpostorChannel::Depth && (width & 3u) == 0u;
            return false;
        }

        bool ValidateSpecChannelFormats(const ImpostorGenerateSpec &spec)
        {
            if (!IsValidChannelFormat(ImpostorChannel::ShadedColor, spec.GetChannelFormat(ImpostorChannel::ShadedColor), spec.width))
                return false;
            if (spec.mode == ImpostorMaterialMode::PBRSurface)
            {
                const ImpostorChannel pbr[] = {
                    ImpostorChannel::BaseColor,
                    ImpostorChannel::Normal,
                    ImpostorChannel::Material,
                    ImpostorChannel::Emissive,
                };
                for (ImpostorChannel ch : pbr)
                    if (!IsValidChannelFormat(ch, spec.GetChannelFormat(ch), spec.width))
                        return false;
            }
            if (spec.depth == ImpostorDepthEncoding::Unorm8)
            {
                if (!IsValidChannelFormat(ImpostorChannel::Depth, spec.GetChannelFormat(ImpostorChannel::Depth), spec.width))
                    return false;
            }
            return true;
        }

        uint64_t TextureFormatBytesPerPixel(const VkFormat format)
        {
            if (format == PF_RGB5A1) return 2ull;
            if (format == PF_R8UN) return 1ull;
            return 4ull;
        }
    }

    uint64_t ImpostorSnapshot::GetTextureBytes() const
    {
        uint64_t bytes = 0u;
        for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
        {
            if (!channels[i])
                continue;
            const uint32_t w = channels[i]->GetWidth();
            const uint32_t h = channels[i]->GetHeight();
            const uint32_t layers = channels[i]->GetLayer();
            const uint32_t mips = channels[i]->GetMipLevel();
            const uint64_t bpp = TextureFormatBytesPerPixel(channels[i]->GetFormat());
            uint64_t mip_texels = 0ull;
            for (uint32_t m = 0u; m < mips; ++m)
            {
                const uint32_t mw = (w >> m) > 1u ? (w >> m) : 1u;
                const uint32_t mh = (h >> m) > 1u ? (h >> m) : 1u;
                mip_texels += static_cast<uint64_t>(mw) * mh;
            }
            bytes += mip_texels * layers * bpp;
        }
        return bytes;
    }

    bool ImpostorSnapshot::IsValid() const
    {
        if (snapshot_id == 0u || job_id == 0u || !owner)
            return false;
        if (spec.schema != kImpostorSpecSchema || spec.width == 0u || spec.height == 0u
         || !ValidateSpecChannelFormats(spec))
            return false;
        const int view_count = layout.views.GetCount();
        if (view_count <= 0 || framings.GetCount() != view_count)
            return false;
        if (!ValidateImpostorBounds(bounds))
            return false;
        const bool pbr = spec.mode == ImpostorMaterialMode::PBRSurface;
        const ImpostorChannel required[] = {
            ImpostorChannel::ShadedColor,
            ImpostorChannel::BaseColor,
            ImpostorChannel::Normal,
            ImpostorChannel::Material,
            ImpostorChannel::Emissive,
        };
        const uint32_t required_count = pbr ? 5u : 1u;
        for (uint32_t i = 0u; i < required_count; ++i)
        {
            ::hgl::render::vulkan::Texture2DArray *tex = channels[static_cast<uint32_t>(required[i])];
            const VkFormat expected = SnapshotOutputFormat(spec.GetChannelFormat(required[i]));
            if (!tex || tex->GetWidth() != spec.width || tex->GetHeight() != spec.height
             || tex->GetLayer() != static_cast<uint32_t>(view_count)
             || tex->GetMipLevel() == 0u
             || (borrowed_channels ? (tex->GetFormat() == VK_FORMAT_UNDEFINED) : (tex->GetFormat() != expected)))
                return false;
        }
        ::hgl::render::vulkan::Texture2DArray *depth = channels[static_cast<uint32_t>(ImpostorChannel::Depth)];
        if (spec.depth == ImpostorDepthEncoding::Unorm8)
        {
            const VkFormat expected_depth = SnapshotOutputFormat(spec.GetChannelFormat(ImpostorChannel::Depth));
            if (!depth || depth->GetWidth() != spec.width || depth->GetHeight() != spec.height
             || depth->GetLayer() != static_cast<uint32_t>(view_count)
             || depth->GetMipLevel() == 0u
             || (borrowed_channels ? (depth->GetFormat() == VK_FORMAT_UNDEFINED) : (depth->GetFormat() != expected_depth)))
                return false;
        }
        else if (depth)
            return false;
        return true;
    }

    struct ImpostorJobManager::Impl
    {
        struct Job
        {
            uint64_t id = 0u;
            ImpostorJobRequest request;
            ImpostorStatus status = ImpostorStatus::Queued;
            ImpostorStatusReason reason = ImpostorStatusReason::None;
            uint32_t total_views = 0u;
            uint32_t completed_views = 0u;
            uint64_t capture_invocations = 0u;
            uint64_t capture_attempts = 0u;
            uint64_t source_key = 0u;
            uint64_t estimated_bytes = 0u;
            ImpostorViewLayout layout;
            ValueArray<ImpostorViewState> view_states;
            ValueArray<float> view_priorities;
            ValueArray<uint32_t> view_ages;
            ValueArray<uint8_t> view_failures;
            ValueArray<uint64_t> view_retry_after_tick;
            ManagedArray<AnsiString> published_names;
            AutoDelete<ImpostorCaptureRenderer> renderer;
            SharedPtr<ImpostorSnapshot> building;
            SharedPtr<ImpostorSnapshot> snapshot;
            bool async_pending = false;
            uint32_t async_layer = 0u;
            bool active_slot = false;
            uint64_t sync_conversion_fallbacks = 0u;
        };

        struct Published
        {
            AnsiString name;
            SharedPtr<ImpostorSnapshot> snapshot;
        };

        GraphicsContext *gc = nullptr;
        scene::TextureManager *tm = nullptr;
        AutoDelete<ImpostorCaptureScratchPool> scratch_pool;
        ManagedArray<Job> jobs;
        ManagedArray<Published> published;
        uint64_t next_job_id = 1u;
        uint64_t next_snapshot_id = 1u;
        uint64_t total_budget_bytes = kDefaultTotalBudgetBytes;
        uint32_t max_active_jobs = kDefaultMaxActiveJobs;
        uint32_t max_captures_per_step = 0u;
        uint32_t max_in_flight_captures = 4u;
        uint32_t schedule_cursor = 0u;
        bool producer_stopped = false;
        bool gpu_resources_released = false;
        bool gpu_wait_required = false;
        uint64_t work_tick = 0u;
        uint64_t sync_conversion_fallbacks = 0u;
        static uint64_t ComputeRetryDelay(const uint8_t failures)
        {
            const uint8_t shift = failures > 5u ? 5u : failures;
            return 1ull << shift;
        }
        static constexpr uint8_t kMaxViewCaptureFailures = 3u;

        uint32_t InFlightCaptureCount() const
        {
            uint32_t count = 0u;
            for (int i = 0; i < jobs.GetCount(); ++i)
                if (jobs[i]->async_pending)
                    ++count;
            return count;
        }

        void MarkViewFailed(Job &job, const int view_index, const ImpostorStatusReason why)
        {
            job.async_pending = false;
            if (view_index >= 0 && view_index < job.view_states.GetCount())
            {
                job.view_states[view_index] = ImpostorViewState::Failed;
                if (job.building && view_index < job.building->view_states.GetCount())
                    job.building->view_states[view_index] = ImpostorViewState::Failed;
                if (job.view_failures[view_index] < 255u)
                    ++job.view_failures[view_index];
                if (view_index < job.view_retry_after_tick.GetCount())
                    job.view_retry_after_tick[view_index] = work_tick
                        + ComputeRetryDelay(job.view_failures[view_index]);
            }
            job.reason = why;
        }

        int PickNextQueuedView(Job &job)
        {
            int best_idx = -1;
            float best_score = -1.0e30f;
            for (int vi = 0; vi < job.view_states.GetCount(); ++vi)
            {
                if (job.view_states[vi] != ImpostorViewState::Queued)
                    continue;
                if (vi < job.view_retry_after_tick.GetCount()
                 && job.view_retry_after_tick[vi] > work_tick)
                    continue;
                const float score = job.view_priorities[vi] + static_cast<float>(job.view_ages[vi]) * 0.25f;
                if (best_idx < 0 || score > best_score + 1.0e-6f)
                {
                    best_idx = vi;
                    best_score = score;
                }
            }
            if (best_idx >= 0)
                for (int vi = 0; vi < job.view_states.GetCount(); ++vi)
                    if (vi != best_idx && job.view_states[vi] == ImpostorViewState::Queued)
                        ++job.view_ages[vi];
            return best_idx;
        }

        bool CompleteAsyncView(Job &job, const ImpostorCaptureRenderer::AsyncPollStatus result,
                               const ImpostorStatusReason why)
        {
            const int layer_index = static_cast<int>(job.async_layer);
            job.async_pending = false;
            if (result == ImpostorCaptureRenderer::AsyncPollStatus::Pending)
            {
                job.async_pending = true;
                return false;
            }
            if (result == ImpostorCaptureRenderer::AsyncPollStatus::Failed)
            {
                MarkViewFailed(job, layer_index, why);
                return false;
            }
            job.view_states[layer_index] = ImpostorViewState::Ready;
            if (job.building && layer_index < job.building->view_states.GetCount())
                job.building->view_states[layer_index] = ImpostorViewState::Ready;
            ++job.sync_conversion_fallbacks;
            ++sync_conversion_fallbacks;
            job.async_layer = 0u;
            job.view_ages[layer_index] = 0u;
            ++job.completed_views;
            ++job.capture_invocations;
            SharedPtr<ImpostorSnapshot> version = SnapshotCurrentStates(job);
            if (version && version->IsValid())
            {
                job.snapshot = version;
                PublishAliases(job, version);
            }
            if (job.completed_views >= job.total_views)
            {
                SharedPtr<ImpostorSnapshot> snapshot = SnapshotCurrentStates(job);
                if (snapshot && snapshot->IsValid())
                    Publish(job, snapshot);
            }
            return true;
        }

        Job *FindJob(const uint64_t job_id)
        {
            for (int i = 0; i < jobs.GetCount(); ++i)
                if (jobs[i]->id == job_id)
                    return jobs[i];
            return nullptr;
        }

        const Job *FindJob(const uint64_t job_id) const
        {
            for (int i = 0; i < jobs.GetCount(); ++i)
                if (jobs[i]->id == job_id)
                    return jobs[i];
            return nullptr;
        }

        uint64_t ActiveBytes() const
        {
            uint64_t bytes = 0u;
            for (int i = 0; i < jobs.GetCount(); ++i)
            {
                const Job *job = jobs[i];
                if (job->status == ImpostorStatus::Queued || job->status == ImpostorStatus::Capturing)
                    bytes += job->estimated_bytes;
            }
            return bytes;
        }

        uint64_t ReservedBytes() const
        {
            // Queued jobs reserve their full snapshot budget before allocation;
            // once Capturing, InitializeSnapshotResources storage is already in
            // ResidentBytes() and must not be counted a second time.
            uint64_t bytes = 0u;
            for (int i = 0; i < jobs.GetCount(); ++i)
            {
                const Job *job = jobs[i];
                if (job->status == ImpostorStatus::Queued
                 || (job->status == ImpostorStatus::Capturing && !job->building))
                    bytes += job->estimated_bytes;
            }
            return bytes;
        }

        static bool HasPendingViews(const Job &job)
        {
            for (int i = 0; i < job.view_states.GetCount(); ++i)
                if (job.view_states[i] == ImpostorViewState::Queued || job.view_states[i] == ImpostorViewState::Capturing)
                    return true;
            return false;
        }

        static bool IsActiveJob(const Job &job)
        {
            return job.active_slot
                && (job.status == ImpostorStatus::Queued || job.status == ImpostorStatus::Capturing);
        }

        static bool HasDueOnDemandWork(const Job &job, const uint64_t tick)
        {
            if (job.async_pending)
                return true;
            for (int i = 0; i < job.view_states.GetCount(); ++i)
            {
                if (job.view_states[i] != ImpostorViewState::Queued)
                    continue;
                if (i < job.view_retry_after_tick.GetCount()
                 && job.view_retry_after_tick[i] > tick)
                    continue;
                return true;
            }
            return false;
        }

        static bool HasRunnableWork(const Job &job, const uint64_t tick)
        {
            if (job.status != ImpostorStatus::Queued && job.status != ImpostorStatus::Capturing)
                return false;
            if (job.request.spec.strategy != ImpostorGenerationStrategy::OnDemand)
                return true;
            return HasDueOnDemandWork(job, tick);
        }

        void RefreshActiveSlots(const uint64_t tick)
        {
            for (int i = 0; i < jobs.GetCount(); ++i)
            {
                Job &job = *jobs[i];
                if (!job.active_slot)
                    continue;
                if (job.status != ImpostorStatus::Queued && job.status != ImpostorStatus::Capturing)
                    job.active_slot = false;
                else if (job.request.spec.strategy == ImpostorGenerationStrategy::OnDemand
                      && !HasDueOnDemandWork(job, tick))
                    job.active_slot = false;
            }
        }

        void ActivateWaitingJobs(const uint64_t tick)
        {
            const uint32_t cap = max_active_jobs > 0u ? max_active_jobs : 1u;
            uint32_t active = ActiveCount();
            const int job_count = jobs.GetCount();
            if (job_count <= 0 || active >= cap)
                return;
            const int start = static_cast<int>(schedule_cursor % static_cast<uint32_t>(job_count));
            for (int offset = 0; offset < job_count && active < cap; ++offset)
            {
                Job &job = *jobs[(start + offset) % job_count];
                if (job.active_slot || !HasRunnableWork(job, tick))
                    continue;
                job.active_slot = true;
                ++active;
            }
        }

        uint32_t ActiveCount() const
        {
            uint32_t count = 0u;
            for (int i = 0; i < jobs.GetCount(); ++i)
                if (IsActiveJob(*jobs[i]))
                    ++count;
            return count;
        }

        uint64_t ResidentBytes() const
        {
            // Every live generated storage version is charged once, including
            // snapshots kept alive only by external consumers after unpublish/job release.
            return TotalLiveStorageBytes();
        }

        void Fail(Job &job, const ImpostorStatusReason why)
        {
            job.status = ImpostorStatus::Failed;
            job.reason = why;
            job.async_pending = false;
            job.active_slot = false;
            job.building = SharedPtr<ImpostorSnapshot>();
            job.renderer = nullptr;
        }

        void CancelJob(Job &job)
        {
            job.status = ImpostorStatus::Cancelled;
            job.reason = ImpostorStatusReason::Cancelled;
            job.active_slot = false;
            job.building = SharedPtr<ImpostorSnapshot>();
            job.renderer = nullptr;
        }

        void StopJobsNonBlocking()
        {
            if (producer_stopped)
                return;
            producer_stopped = true;
            for (int i = 0; i < jobs.GetCount(); ++i)
            {
                Job *job = jobs[i];
                if (!job)
                    continue;
                if (job->status == ImpostorStatus::Queued
                 || job->status == ImpostorStatus::Capturing)
                    job->status = ImpostorStatus::Cancelled;
                job->active_slot = false;
                job->reason = ImpostorStatusReason::Cancelled;
                job->async_pending = false;
                job->building = SharedPtr<ImpostorSnapshot>();
                // Keep renderer alive until GPU quiescence is proven; destroying
                // it here could free in-flight targets before WaitIdle/quiesce.
            }
            if (jobs.GetCount() > 0 || published.GetCount() > 0)
                gpu_wait_required = true;
        }

        void ReleaseGpuResourcesNoWait()
        {
            for (int i = 0; i < jobs.GetCount(); ++i)
            {
                Job *job = jobs[i];
                if (!job)
                    continue;
                job->renderer = nullptr;
                job->building = SharedPtr<ImpostorSnapshot>();
                job->snapshot = SharedPtr<ImpostorSnapshot>();
                job->async_pending = false;
            }
            if (scratch_pool)
                scratch_pool->Clear();
            published.ClearAndDeallocate();
            jobs.ClearAndDeallocate();
            gpu_resources_released = true;
            gpu_wait_required = false;
        }

        void Publish(Job &job, SharedPtr<ImpostorSnapshot> snapshot)
        {
            job.snapshot = snapshot;
            job.status = ImpostorStatus::Ready;
            job.reason = ImpostorStatusReason::None;
            job.active_slot = false;
            job.building = SharedPtr<ImpostorSnapshot>();
            job.renderer = nullptr;

            for (int ni = 0; ni < job.published_names.GetCount(); ++ni)
            {
                const AnsiString &alias = *job.published_names[ni];
                bool updated = false;
                for (int i = 0; i < published.GetCount(); ++i)
                {
                    if (published[i]->name == alias)
                    {
                        published[i]->snapshot = snapshot;
                        updated = true;
                        break;
                    }
                }
                if (!updated)
                {
                    Published *entry = published.Create();
                    entry->name = alias;
                    entry->snapshot = snapshot;
                }
            }
        }

        static bool SameStringVector(const auto &a, const auto &b)
        {
            if (a.size() != b.size())
                return false;
            for (size_t i = 0u; i < a.size(); ++i)
                if (a[i] != b[i])
                    return false;
            return true;
        }

        static bool SameMaterialRecipe(const mtl::MaterialRecipe &a, const mtl::MaterialRecipe &b)
        {
            if (a.recipe_name != b.recipe_name || a.domain != b.domain
             || a.surface_module_name != b.surface_module_name
             || a.has_sampler_names != b.has_sampler_names
             || !SameStringVector(a.sampler_names, b.sampler_names)
             || a.has_compile_defines != b.has_compile_defines
             || !SameStringVector(a.compile_defines, b.compile_defines)
             || !mtl::IsSameVertexNodeConfig(a.vertex_node_config, b.vertex_node_config)
             || a.mesh_shader_mode != b.mesh_shader_mode)
                return false;
            const mtl::MaterialRenderStateOverrides &sa = a.render_state_overrides;
            const mtl::MaterialRenderStateOverrides &sb = b.render_state_overrides;
            if (sa.has_alpha_test != sb.has_alpha_test || sa.alpha_test != sb.alpha_test
             || sa.has_alpha_cutoff != sb.has_alpha_cutoff || sa.alpha_cutoff != sb.alpha_cutoff
             || sa.has_dither != sb.has_dither || sa.dither != sb.dither
             || sa.has_pipeline_config != sb.has_pipeline_config
             || !(sa.pipeline_config == sb.pipeline_config)
             || sa.pipeline_config_mask != sb.pipeline_config_mask)
                return false;
            if (a.textures.size() != b.textures.size())
                return false;
            for (size_t i = 0u; i < a.textures.size(); ++i)
            {
                const mtl::RecipeTextureBinding &ta = a.textures[i];
                const mtl::RecipeTextureBinding &tb = b.textures[i];
                if (ta.texture_name != tb.texture_name || ta.resource_id != tb.resource_id
                 || !(ta.texture == tb.texture) || ta.required != tb.required
                 || ta.array_layer != tb.array_layer || ta.auto_mipmaps != tb.auto_mipmaps)
                    return false;
            }
            return a.material_ssbo_binding.ssbo_type == b.material_ssbo_binding.ssbo_type
                && a.material_ssbo_binding.ssbo_id == b.material_ssbo_binding.ssbo_id
                && a.material_ssbo_binding.data_index == b.material_ssbo_binding.data_index
                && a.fallback_error_kind == b.fallback_error_kind
                && memcmp(a.fallback_marker_color, b.fallback_marker_color,
                          sizeof(a.fallback_marker_color)) == 0;
        }

        static bool SameProxyIdentity(const ImpostorCaptureProxy &a, const ImpostorCaptureProxy &b)
        {
            return a.source_identity == b.source_identity
                && a.primitive_handle.low == b.primitive_handle.low
                && a.primitive_handle.high == b.primitive_handle.high
                && a.geometry == b.geometry
                && memcmp(&a.world_matrix, &b.world_matrix, sizeof(a.world_matrix)) == 0
                && SameMaterialRecipe(a.recipe, b.recipe);
        }

        static bool SameSourceIdentity(const ImpostorJobRequest &a, const ImpostorJobRequest &b)
        {
            const ImpostorGenerateSpec &sa = a.spec;
            const ImpostorGenerateSpec &sb = b.spec;
            if (sa.schema != sb.schema || sa.source_version != sb.source_version
             || sa.mode != sb.mode || sa.depth != sb.depth
             || sa.material_policy != sb.material_policy || sa.strategy != sb.strategy
             || sa.views.distribution != sb.views.distribution
             || sa.views.azimuth_count != sb.views.azimuth_count
             || sa.views.elevation_count != sb.views.elevation_count
             || sa.views.base_elevation_deg != sb.views.base_elevation_deg
             || sa.views.min_elevation_deg != sb.views.min_elevation_deg
             || sa.views.max_elevation_deg != sb.views.max_elevation_deg
             || sa.width != sb.width || sa.height != sb.height || sa.alpha_cutoff != sb.alpha_cutoff
             || memcmp(sa.light_direction, sb.light_direction, sizeof(sa.light_direction)) != 0
             || memcmp(sa.light_color, sb.light_color, sizeof(sa.light_color)) != 0
             || memcmp(sa.ambient_color, sb.ambient_color, sizeof(sa.ambient_color)) != 0)
                return false;
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
                if (sa.channel_formats[i] != sb.channel_formats[i])
                    return false;
            const int ac = a.proxies ? a.proxies->GetCount() : 0;
            const int bc = b.proxies ? b.proxies->GetCount() : 0;
            if (ac != bc || (ac == 0 && a.model_uri != b.model_uri))
                return false;
            for (int i = 0; i < ac; ++i)
                if (!SameProxyIdentity(*a.proxies->GetData()[i], *b.proxies->GetData()[i]))
                    return false;
            return true;
        }

        SharedPtr<ImpostorSnapshot> SnapshotCurrentStates(const Job &job)
        {
            const SharedPtr<ImpostorSnapshot> &building = job.building;
            if (!building || !building->storage)
                return SharedPtr<ImpostorSnapshot>();
            SharedPtr<ImpostorSnapshot> version(new ImpostorSnapshot());
            version->snapshot_id = next_snapshot_id++;
            version->job_id = building->job_id;
            version->spec = building->spec;
            version->layout = building->layout;
            version->bounds = building->bounds;
            version->unit = building->unit;
            version->anchor = building->anchor;
            version->framings = building->framings;
            version->resolved_model_path = building->resolved_model_path;
            version->owner = building->owner;
            version->storage = building->storage;
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
                version->channels[i] = building->channels[i];
            version->view_states.Reserve(building->view_states.GetCount());
            for (int i = 0; i < building->view_states.GetCount(); ++i)
                version->view_states.Add(building->view_states[i]);
            return version;
        }

        void PublishAliases(const Job &job, const SharedPtr<ImpostorSnapshot> &snapshot)
        {
            for (int ni = 0; ni < job.published_names.GetCount(); ++ni)
            {
                const AnsiString &alias = *job.published_names[ni];
                bool updated = false;
                for (int pi = 0; pi < published.GetCount(); ++pi)
                    if (published[pi]->name == alias)
                    {
                        published[pi]->snapshot = snapshot;
                        updated = true;
                        break;
                    }
                if (!updated)
                {
                    Published *entry = published.Create();
                    entry->name = alias;
                    entry->snapshot = snapshot;
                }
            }
        }

        SharedPtr<ImpostorSnapshot> InitializeSnapshotResources(Job &job)
        {
            if (!tm || !job.renderer)
                return SharedPtr<ImpostorSnapshot>();
            const ImpostorGenerateSpec &spec = job.request.spec;
            const int view_count = job.layout.views.GetCount();
            if (view_count <= 0 || !ValidateSpecChannelFormats(spec))
                return SharedPtr<ImpostorSnapshot>();

            SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
            snapshot->snapshot_id = next_snapshot_id++;
            snapshot->job_id = job.id;
            snapshot->spec = spec;
            snapshot->layout = job.layout;
            snapshot->bounds = job.renderer->GetBounds();
            snapshot->resolved_model_path = job.renderer->GetResolvedModelPath();
            snapshot->owner = tm;
            snapshot->storage = SharedPtr<ImpostorSnapshotStorage>(new ImpostorSnapshotStorage());
            snapshot->storage->owner = tm;
            snapshot->framings.Reserve(view_count);
            snapshot->view_states.Reserve(view_count);
            for (int i = 0; i < view_count; ++i)
            {
                ImpostorViewFraming framing;
                if (!job.renderer->GetFraming(static_cast<uint32_t>(i), framing))
                    return SharedPtr<ImpostorSnapshot>();
                snapshot->framings.Add(framing);
                snapshot->view_states.Add(ImpostorViewState::Missing);
            }

            ImpostorChannel channel_list[6];
            uint32_t channel_count = 0u;
            channel_list[channel_count++] = ImpostorChannel::ShadedColor;
            if (spec.mode == ImpostorMaterialMode::PBRSurface)
            {
                channel_list[channel_count++] = ImpostorChannel::BaseColor;
                channel_list[channel_count++] = ImpostorChannel::Normal;
                channel_list[channel_count++] = ImpostorChannel::Material;
                channel_list[channel_count++] = ImpostorChannel::Emissive;
            }
            if (spec.depth == ImpostorDepthEncoding::Unorm8)
                channel_list[channel_count++] = ImpostorChannel::Depth;
            for (uint32_t i = 0u; i < channel_count; ++i)
            {
                const ImpostorChannel channel = channel_list[i];
                const VkFormat format = SnapshotOutputFormat(spec.GetChannelFormat(channel));
                AnsiString array_name = "Impostor_";
                array_name += spec.name;
                array_name += "_" + AnsiString::numberOf(static_cast<int>(job.id));
                array_name += "_" + AnsiString(GetImpostorChannelName(channel));
                AutoDelete<::hgl::render::vulkan::TextureCreateInfo> tci(new ::hgl::render::vulkan::TextureCreateInfo(format));
                if (!tci)
                    return SharedPtr<ImpostorSnapshot>();
                tci->extent.width = spec.width;
                tci->extent.height = spec.height;
                tci->extent.depth = static_cast<uint32_t>(view_count);
                tci->origin_mipmaps = 1u;
                tci->target_mipmaps = 1u;
                tci->usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                ::hgl::render::vulkan::Texture2DArray *array = tm->CreateTexture2DArray(tci.Finish());
                if (!array)
                    return SharedPtr<ImpostorSnapshot>();
                snapshot->storage->channels[static_cast<uint32_t>(channel)] = array;
                snapshot->channels[static_cast<uint32_t>(channel)] = array;
            }
            snapshot->storage->RefreshResidentBytes();
            if (!snapshot->IsValid())
                return SharedPtr<ImpostorSnapshot>();
            return snapshot;
        }

        bool Advance(Job &job, const uint32_t max_captures_allowed, uint32_t &used_captures)
        {
            uint32_t capture_budget = max_captures_allowed;
            uint32_t local_used = 0u;
            if (job.status == ImpostorStatus::Queued)
            {
                job.renderer = new ImpostorCaptureRenderer(gc, scratch_pool);
                ImpostorStatusReason reason = ImpostorStatusReason::None;
                const bool init_ok = (job.request.proxies && job.request.proxies->GetCount() > 0)
                    ? job.renderer->InitializeFromProxies(job.request.spec, *job.request.proxies, &reason)
                    : job.renderer->Initialize(job.request.spec, job.request.model_uri, &reason);
                if (!init_ok)
                {
                    ++used_captures;
                    ++local_used;
                    Fail(job, reason);
                    return false;
                }
                SharedPtr<ImpostorSnapshot> building = InitializeSnapshotResources(job);
                if (!building)
                {
                    ++used_captures;
                    ++local_used;
                    Fail(job, ImpostorStatusReason::GpuFailed);
                    return false;
                }
                job.building = building;
                job.status = ImpostorStatus::Capturing;
                // 初始化本身也是本步有界 GPU 工作；不能用无限捕获预算绕过节流。
                ++used_captures;
                ++local_used;
                if (capture_budget <= 1u)
                    return true;
                --capture_budget;
            }
            if (job.status != ImpostorStatus::Capturing || !job.building)
                return false;

            if (job.request.spec.strategy == ImpostorGenerationStrategy::OnDemand)
            {
                uint32_t budget = job.request.views_per_step > 0u ? job.request.views_per_step : 1u;
                if (capture_budget < budget)
                    budget = capture_budget;
                for (uint32_t step = 0u; step < budget; ++step)
                {
                    int best_idx = -1;
                    float best_score = -1.0e30f;
                    for (int vi = 0; vi < job.view_states.GetCount(); ++vi)
                    {
                        if (job.view_states[vi] != ImpostorViewState::Queued)
                            continue;
                        if (vi < job.view_retry_after_tick.GetCount()
                         && job.view_retry_after_tick[vi] > work_tick)
                            continue;
                        const float score = job.view_priorities[vi] + static_cast<float>(job.view_ages[vi]) * 0.25f;
                        if (best_idx < 0 || score > best_score + 1.0e-6f)
                        {
                            best_idx = vi;
                            best_score = score;
                        }
                    }
                    if (best_idx < 0)
                        break;

                    for (int vi = 0; vi < job.view_states.GetCount(); ++vi)
                        if (vi != best_idx && job.view_states[vi] == ImpostorViewState::Queued)
                            ++job.view_ages[vi];

                    const uint32_t layer = static_cast<uint32_t>(best_idx);
                    job.view_states[best_idx] = ImpostorViewState::Capturing;
                    job.building->view_states[best_idx] = ImpostorViewState::Capturing;
                    ImpostorStatusReason reason = ImpostorStatusReason::None;
                    ++job.capture_attempts;
                    ++used_captures;
                    ++local_used;
                    if (!job.renderer->CaptureViewToTextures(layer, job.building->channels, &reason))
                    {
                        job.view_states[best_idx] = ImpostorViewState::Failed;
                        job.building->view_states[best_idx] = ImpostorViewState::Failed;
                        if (job.view_failures[best_idx] < 255u)
                            ++job.view_failures[best_idx];
                        if (best_idx < job.view_retry_after_tick.GetCount())
                            job.view_retry_after_tick[best_idx] = work_tick
                                + ComputeRetryDelay(job.view_failures[best_idx]);
                        job.reason = reason;
                        if (local_used >= capture_budget)
                            break;
                        continue;
                    }
                    job.view_states[best_idx] = ImpostorViewState::Ready;
                    job.building->view_states[best_idx] = ImpostorViewState::Ready;
                    job.view_ages[best_idx] = 0u;
                    ++job.completed_views;
                    ++job.capture_invocations;
                    ++job.sync_conversion_fallbacks;
                    ++sync_conversion_fallbacks;

                    SharedPtr<ImpostorSnapshot> version = SnapshotCurrentStates(job);
                    if (version && version->IsValid())
                    {
                        job.snapshot = version;
                        PublishAliases(job, version);
                    }
                }

                if (job.completed_views >= job.total_views)
                {
                    SharedPtr<ImpostorSnapshot> snapshot = SnapshotCurrentStates(job);
                    if (snapshot && snapshot->IsValid())
                        Publish(job, snapshot);
                }
                return true;
            }

            const uint32_t remaining = job.total_views - job.completed_views;
            uint32_t count = job.request.views_per_step;
            if (count == 0u || count > remaining)
                count = remaining;
            if (capture_budget < count)
                count = capture_budget;
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t layer = job.completed_views;
                ImpostorStatusReason reason = ImpostorStatusReason::None;
                ++job.capture_attempts;
                ++used_captures;
                ++local_used;
                if (!job.renderer->CaptureViewToTextures(layer, job.building->channels, &reason))
                {
                    Fail(job, reason);
                    return false;
                }
                job.view_states[static_cast<int>(layer)] = ImpostorViewState::Ready;
                job.building->view_states[static_cast<int>(layer)] = ImpostorViewState::Ready;
                ++job.completed_views;
                ++job.capture_invocations;
                ++job.sync_conversion_fallbacks;
                ++sync_conversion_fallbacks;
            }
            if (job.completed_views >= job.total_views)
            {
                SharedPtr<ImpostorSnapshot> snapshot = SnapshotCurrentStates(job);
                if (!snapshot || !snapshot->IsValid())
                {
                    Fail(job, ImpostorStatusReason::GpuFailed);
                    return false;
                }
                Publish(job, snapshot);
            }
            return true;
        }

        bool ValidateRequest(const ImpostorJobRequest &request, ImpostorViewLayout &layout, uint64_t &estimated_bytes,
                             ImpostorStatusReason *reason) const
        {
            const ImpostorGenerateSpec &spec = request.spec;
            const bool has_proxies = request.proxies && request.proxies->GetCount() > 0;
            if (spec.schema != kImpostorSpecSchema || spec.name.IsEmpty()
             || (!has_proxies && request.model_uri.IsEmpty())
             || spec.width == 0u || spec.height == 0u || spec.width > 4096u || spec.height > 4096u
             || !ValidateSpecChannelFormats(spec)
             || !hgl::math::IsFiniteValue(spec.alpha_cutoff)
             || (spec.mode != ImpostorMaterialMode::FixedColor && spec.mode != ImpostorMaterialMode::PBRSurface)
             || (spec.material_policy != ImpostorMaterialPolicy::Strict && spec.material_policy != ImpostorMaterialPolicy::ExplicitApproximate)
             || (spec.depth != ImpostorDepthEncoding::None && spec.depth != ImpostorDepthEncoding::Unorm8)
             || request.views_per_step == 0u || request.views_per_step > kMaxViewsPerStep
             || request.max_bytes == 0u)
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (!BuildImpostorViewLayout(spec.views, layout))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            uint64_t per_view_bytes = 0ull;
            per_view_bytes += static_cast<uint64_t>(spec.width) * spec.height
                            * GetImpostorOutputBytesPerPixel(spec.GetChannelFormat(ImpostorChannel::ShadedColor));
            if (spec.mode == ImpostorMaterialMode::PBRSurface)
            {
                const ImpostorChannel pbr[] = {
                    ImpostorChannel::BaseColor,
                    ImpostorChannel::Normal,
                    ImpostorChannel::Material,
                    ImpostorChannel::Emissive,
                };
                for (ImpostorChannel ch : pbr)
                    per_view_bytes += static_cast<uint64_t>(spec.width) * spec.height
                                    * GetImpostorOutputBytesPerPixel(spec.GetChannelFormat(ch));
            }
            if (spec.depth == ImpostorDepthEncoding::Unorm8)
            {
                per_view_bytes += static_cast<uint64_t>(spec.width) * spec.height
                                * GetImpostorOutputBytesPerPixel(spec.GetChannelFormat(ImpostorChannel::Depth));
            }
            estimated_bytes = per_view_bytes * static_cast<uint64_t>(layout.views.GetCount());
            const uint64_t resident = ResidentBytes();
            const uint64_t reserved = ReservedBytes();
            if (estimated_bytes > request.max_bytes || estimated_bytes > total_budget_bytes
             || resident > total_budget_bytes - estimated_bytes
             || reserved > total_budget_bytes - estimated_bytes - resident)
            {
                if (reason) *reason = ImpostorStatusReason::OutOfMemory;
                return false;
            }
            // The active-job cap is a scheduling limit, not an admission
            // rejection: new species queue in memory budget and wait for an
            // active slot instead of being refused outright.
            return true;
        }
    };

    ImpostorJobManager::ImpostorJobManager(GraphicsContext *gc)
        : impl_(new Impl())
    {
        impl_->gc = gc;
        if (gc)
        {
            impl_->tm = gc->GetTextureManager();
            impl_->scratch_pool = new ImpostorCaptureScratchPool(gc);
        }
    }

    ImpostorJobManager::~ImpostorJobManager()
    {
        Shutdown();
    }

    void ImpostorJobManager::StopProducers()
    {
        if (!impl_)
            return;
        impl_->StopJobsNonBlocking();
    }

    void ImpostorJobManager::ReleaseAfterGpuQuiesce()
    {
        if (!impl_)
            return;
        if (!impl_->producer_stopped)
            impl_->StopJobsNonBlocking();
        if (impl_->gpu_resources_released)
            return;
        // Caller has proven device quiescence (or device is empty/lost).
        impl_->gpu_wait_required = false;
        impl_->ReleaseGpuResourcesNoWait();
    }

    bool ImpostorJobManager::IsProducerStopped() const
    {
        return impl_ && impl_->producer_stopped;
    }

    void ImpostorJobManager::Shutdown()
    {
        if (!impl_)
            return;
        // Context close already stopped and released after proving GPU quiesce:
        // destructor must neither wait again nor release twice.
        if (impl_->producer_stopped && impl_->gpu_resources_released)
        {
            impl_->producer_stopped = false;
            return;
        }
        impl_->StopJobsNonBlocking();
        if (!impl_->gpu_resources_released)
        {
            if (impl_->gpu_wait_required && impl_->gc)
                if (::hgl::render::vulkan::Device *device = impl_->gc->GetDevice())
                    device->WaitIdle();
            impl_->gpu_wait_required = false;
            impl_->ReleaseGpuResourcesNoWait();
        }
        // Standalone Shutdown remains reusable (existing lifecycle contract).
        impl_->producer_stopped = false;
        impl_->gpu_resources_released = false;
    }

    void ImpostorJobManager::SetBudget(const uint64_t max_total_bytes, const uint32_t max_active_jobs)
    {
        if (!impl_)
            return;
        impl_->total_budget_bytes = max_total_bytes;
        impl_->max_active_jobs = max_active_jobs;
    }

    void ImpostorJobManager::SetMaxCapturesPerStep(const uint32_t max_captures)
    {
        if (!impl_)
            return;
        impl_->max_captures_per_step = max_captures;
    }

    namespace
    {
        uint64_t ComputeSourceKeyCanonical(const ImpostorGenerateSpec &spec, const AnsiString &model_uri)
        {
            hgl::hash::FNV1aHasher64 h;
            h << spec.schema
              << static_cast<uint8_t>(spec.mode)
              << static_cast<uint8_t>(spec.depth)
              << static_cast<uint8_t>(spec.strategy)
              << static_cast<uint8_t>(spec.material_policy)
              << spec.source_version
              << static_cast<uint8_t>(spec.views.distribution)
              << spec.views.azimuth_count
              << spec.views.elevation_count
              << spec.views.base_elevation_deg
              << spec.views.min_elevation_deg
              << spec.views.max_elevation_deg
              << spec.width
              << spec.height
              << spec.alpha_cutoff;
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
                h << static_cast<uint8_t>(spec.channel_formats[i]);
            h.AppendBytes(spec.light_direction, sizeof(spec.light_direction));
            h.AppendBytes(spec.light_color, sizeof(spec.light_color));
            h.AppendBytes(spec.ambient_color, sizeof(spec.ambient_color));
            if (!model_uri.IsEmpty())
                h.AppendBytes(model_uri.c_str(), static_cast<size_t>(model_uri.Length()));
            return h.Result();
        }
    }

    uint64_t ImpostorJobManager::ComputeSourceKey(const ImpostorGenerateSpec &spec, const AnsiString &model_uri) const
    {
        return ComputeSourceKeyCanonical(spec, model_uri);
    }

    uint64_t ImpostorJobManager::ComputeRequestSourceIndexKey(const ImpostorJobRequest &request)
    {
        if (!request.proxies || request.proxies->GetCount() == 0)
            return ComputeSourceKeyCanonical(request.spec, request.model_uri);
        // 代理集合的身份由后续字段决定；发布别名（spec.name）不参与来源索引。
        const AnsiString proxy_source_token("__impostor_proxy_source__");
        const uint64_t base = ComputeSourceKeyCanonical(request.spec, proxy_source_token);
        hgl::hash::FNV1aHasher64 h;
        h << base << static_cast<uint32_t>(request.proxies->GetCount());
        for (int i = 0; i < request.proxies->GetCount(); ++i)
        {
            const ImpostorCaptureProxy &p = *request.proxies->GetData()[i];
            h << p.primitive_handle.low << p.primitive_handle.high;
            if (!p.source_identity.IsEmpty())
                h.AppendBytes(p.source_identity.c_str(), static_cast<size_t>(p.source_identity.Length()));
            h.AppendBytes(&p.world_matrix, sizeof(p.world_matrix));
            h << static_cast<uint8_t>(p.recipe.domain)
              << p.recipe.render_state_overrides.has_alpha_test
              << p.recipe.render_state_overrides.alpha_test
              << p.recipe.render_state_overrides.has_alpha_cutoff
              << p.recipe.render_state_overrides.alpha_cutoff
              << p.recipe.render_state_overrides.has_dither
              << p.recipe.render_state_overrides.dither
              << p.recipe.render_state_overrides.has_pipeline_config;
            if (!p.recipe.recipe_name.empty())
                h.AppendBytes(p.recipe.recipe_name.data(), p.recipe.recipe_name.size());
            for (const auto &texture : p.recipe.textures)
            {
                if (!texture.texture_name.empty())
                    h.AppendBytes(texture.texture_name.data(), texture.texture_name.size());
                if (!texture.resource_id.empty())
                    h.AppendBytes(texture.resource_id.data(), texture.resource_id.size());
                h << texture.array_layer << texture.required << texture.auto_mipmaps;
            }
            h << p.recipe.material_ssbo_binding.ssbo_id << p.recipe.material_ssbo_binding.data_index;
        }
        return h.Result();
    }

    uint64_t ImpostorJobManager::ComputeRequestSourceKey(const ImpostorJobRequest &request) const
    {
        return ComputeRequestSourceIndexKey(request);
    }

    bool ImpostorJobManager::IsSameSourceRequest(const ImpostorJobRequest &a, const ImpostorJobRequest &b)
    {
        return Impl::SameSourceIdentity(a, b);
    }

    uint64_t ImpostorJobManager::Submit(const ImpostorJobRequest &request, ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        if (impl_ && impl_->producer_stopped)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::Cancelled;
            return 0u;
        }
        if (!impl_ || !impl_->gc || !impl_->tm)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::GpuFailed;
            return 0u;
        }
        ImpostorViewLayout layout;
        uint64_t estimated_bytes = 0u;
        if (!impl_->ValidateRequest(request, layout, estimated_bytes, out_reason))
            return 0u;

        Impl::Job *job = impl_->jobs.Create();
        job->id = impl_->next_job_id++;
        job->request = request;
        job->layout = layout;
        job->status = ImpostorStatus::Queued;
        job->reason = ImpostorStatusReason::None;
        job->total_views = static_cast<uint32_t>(layout.views.GetCount());
        job->completed_views = 0u;
        job->capture_invocations = 0u;
        job->source_key = ComputeRequestSourceKey(request);
        *job->published_names.Create() = request.spec.name;
        job->estimated_bytes = estimated_bytes;
        job->view_states.Resize(static_cast<int>(job->total_views));
        job->view_priorities.Resize(static_cast<int>(job->total_views));
        job->view_ages.Resize(static_cast<int>(job->total_views));
        job->view_failures.Resize(static_cast<int>(job->total_views));
        job->view_retry_after_tick.Resize(static_cast<int>(job->total_views));
        for (int i = 0; i < static_cast<int>(job->total_views); ++i)
        {
            job->view_states[i] = ImpostorViewState::Missing;
            job->view_priorities[i] = 0.0f;
            job->view_ages[i] = 0u;
            job->view_failures[i] = 0u;
            job->view_retry_after_tick[i] = 0u;
        }
        return job->id;
    }

    uint64_t ImpostorJobManager::FindOrSubmitOnDemand(const ImpostorJobRequest &request, ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        if (!impl_)
            return 0u;
        if (impl_->producer_stopped)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::Cancelled;
            return 0u;
        }
        ImpostorJobRequest req = request;
        req.spec.strategy = ImpostorGenerationStrategy::OnDemand;
        const uint64_t key = ComputeRequestSourceKey(req);
        for (int i = 0; i < impl_->jobs.GetCount(); ++i)
        {
            Impl::Job *job = impl_->jobs[i];
            if (job->source_key == key
             && job->request.spec.strategy == ImpostorGenerationStrategy::OnDemand
             && Impl::SameSourceIdentity(job->request, req)
             && (job->status == ImpostorStatus::Queued
              || job->status == ImpostorStatus::Capturing
              || job->status == ImpostorStatus::Ready))
            {
                bool known = false;
                for (int ni = 0; ni < job->published_names.GetCount(); ++ni)
                    if (*job->published_names[ni] == req.spec.name)
                    { known = true; break; }
                if (!known)
                {
                    *job->published_names.Create() = req.spec.name;
                    if (job->snapshot)
                    {
                        SharedPtr<ImpostorSnapshot> published_snapshot = job->snapshot;
                        for (int pi = 0; pi < impl_->published.GetCount(); ++pi)
                            if (impl_->published[pi]->name == req.spec.name)
                            { impl_->published[pi]->snapshot = published_snapshot; known = true; break; }
                        if (!known)
                        {
                            Impl::Published *entry = impl_->published.Create();
                            entry->name = req.spec.name;
                            entry->snapshot = published_snapshot;
                        }
                    }
                }
                return job->id;
            }
        }
        return Submit(req, out_reason);
    }

    bool ImpostorJobManager::RequestView(const uint64_t job_id, const uint32_t layer, const float priority)
    {
        if (!impl_)
            return false;
        Impl::Job *job = impl_->FindJob(job_id);
        if (!job || layer >= job->total_views)
            return false;
        if (job->status == ImpostorStatus::Cancelled)
            return false;
        const int idx = static_cast<int>(layer);
        const ImpostorViewState st = job->view_states[idx];
        if (st == ImpostorViewState::Ready || st == ImpostorViewState::Capturing)
            return true;
        if (st == ImpostorViewState::Queued)
        {
            if (priority > job->view_priorities[idx])
                job->view_priorities[idx] = priority;
            return true;
        }
        if (st == ImpostorViewState::Failed && job->view_failures[idx] >= Impl::kMaxViewCaptureFailures)
            return false;
        if (st == ImpostorViewState::Missing && idx < job->view_retry_after_tick.GetCount())
            job->view_retry_after_tick[idx] = 0u;
        if (st == ImpostorViewState::Failed && idx < job->view_retry_after_tick.GetCount())
            job->view_retry_after_tick[idx] = impl_->work_tick
                + Impl::ComputeRetryDelay(job->view_failures[idx]);
        job->view_states[idx] = ImpostorViewState::Queued;
        job->view_priorities[idx] = priority;
        job->view_ages[idx] = 0u;
        if (job->building && idx < job->building->view_states.GetCount())
            job->building->view_states[idx] = ImpostorViewState::Queued;
        return true;
    }

    uint32_t ImpostorJobManager::RequestViewsForScene(const uint64_t job_id,
                                                      const ImpostorBillboardCamera *cameras,
                                                      const uint32_t camera_count,
                                                      const glm::mat4 *instance_transforms,
                                                      const float *instance_weights,
                                                      const uint32_t instance_count,
                                                      const ImpostorOutsidePolicy policy)
    {
        if (!impl_ || !cameras || camera_count == 0u || !instance_transforms || instance_count == 0u)
            return 0u;
        Impl::Job *job = impl_->FindJob(job_id);
        if (!job || job->status == ImpostorStatus::Cancelled || job->status == ImpostorStatus::Failed)
            return 0u;
        const ImpostorBounds bounds = job->renderer
            ? job->renderer->GetBounds()
            : (job->snapshot ? job->snapshot->bounds : ImpostorBounds{ glm::vec3(-1.0f), glm::vec3(1.0f) });
        const glm::vec3 local_center = (bounds.min + bounds.max) * 0.5f;

        uint32_t newly_queued = 0u;
        for (uint32_t ci = 0u; ci < camera_count; ++ci)
        {
            const ImpostorBillboardCamera &cam = cameras[ci];
            for (uint32_t ii = 0u; ii < instance_count; ++ii)
            {
                const glm::mat4 &m2w = instance_transforms[ii];
                const glm::vec3 world_center = glm::vec3(m2w * glm::vec4(local_center, 1.0f));
                glm::vec3 local_dir(0.0f);
                bool in_dom = false;
                if (!ComputeLocalViewDirection(m2w, world_center, cam.position,
                                               cam.orthographic, cam.forward, local_dir, in_dom))
                    continue;
                ImpostorViewSelection sel;
                if (!SelectImpostorView(job->layout, local_dir, policy, sel) || sel.fallback_to_model)
                    continue;
                const float w = (instance_weights && instance_weights[ii] > 0.0f) ? instance_weights[ii] : 1.0f;
                const int idx = static_cast<int>(sel.layer);
                const bool was_missing = (job->view_states[idx] == ImpostorViewState::Missing
                                       || job->view_states[idx] == ImpostorViewState::Failed);
                if (RequestView(job_id, sel.layer, w) && was_missing)
                    ++newly_queued;
            }
        }
        return newly_queued;
    }

    uint32_t ImpostorJobManager::CancelQueuedViews(const uint64_t job_id, const uint32_t *keep_layers, const uint32_t keep_count)
    {
        if (!impl_)
            return 0u;
        Impl::Job *job = impl_->FindJob(job_id);
        if (!job)
            return 0u;
        uint32_t cancelled = 0u;
        for (int vi = 0; vi < job->view_states.GetCount(); ++vi)
        {
            if (job->view_states[vi] != ImpostorViewState::Queued)
                continue;

            bool keep = false;
            if (keep_layers)
            {
                for (uint32_t ki = 0u; ki < keep_count; ++ki)
                {
                    if (keep_layers[ki] == static_cast<uint32_t>(vi))
                    {
                        keep = true;
                        break;
                    }
                }
            }
            if (!keep)
            {
                job->view_states[vi] = ImpostorViewState::Missing;
                job->view_priorities[vi] = 0.0f;
                job->view_ages[vi] = 0u;
                if (job->building && vi < job->building->view_states.GetCount())
                    job->building->view_states[vi] = ImpostorViewState::Missing;
                ++cancelled;
            }
        }
        if (cancelled > 0u)
            impl_->RefreshActiveSlots(impl_->work_tick);
        return cancelled;
    }

    ImpostorViewState ImpostorJobManager::GetViewState(const uint64_t job_id, const uint32_t layer) const
    {
        if (!impl_)
            return ImpostorViewState::Missing;
        const Impl::Job *job = impl_->FindJob(job_id);
        if (!job || layer >= job->total_views)
            return ImpostorViewState::Missing;
        return job->view_states[static_cast<int>(layer)];
    }

    uint32_t ImpostorJobManager::GetJobCaptureCount(const uint64_t job_id) const
    {
        if (!impl_)
            return 0u;
        const Impl::Job *job = impl_->FindJob(job_id);
        return job ? static_cast<uint32_t>(job->capture_invocations) : 0u;
    }

    uint32_t ImpostorJobManager::Step()
    {
        if (!impl_ || impl_->producer_stopped)
            return 0u;
        ++impl_->work_tick;
        uint32_t advanced = 0u;
        uint32_t used_captures = 0u;
        const uint32_t global_cap = impl_->max_captures_per_step > 0u
            ? impl_->max_captures_per_step : UINT32_MAX;
        const int job_count = impl_->jobs.GetCount();
        if (job_count <= 0)
            return 0u;
        impl_->RefreshActiveSlots(impl_->work_tick);
        impl_->ActivateWaitingJobs(impl_->work_tick);
        const int start = static_cast<int>(impl_->schedule_cursor % static_cast<uint32_t>(job_count));
        for (int offset = 0; offset < job_count && used_captures < global_cap; ++offset)
        {
            const int index = (start + offset) % job_count;
            Impl::Job *job = impl_->jobs[index];
            if (!job->active_slot)
                continue;
            if (job->status != ImpostorStatus::Queued && job->status != ImpostorStatus::Capturing)
            {
                job->active_slot = false;
                continue;
            }
            const uint32_t remaining_budget = global_cap - used_captures;
            if (remaining_budget == 0u)
                break;
            impl_->Advance(*job, remaining_budget, used_captures);
            ++advanced;
            impl_->RefreshActiveSlots(impl_->work_tick);
        }
        impl_->schedule_cursor = static_cast<uint32_t>((start + 1) % job_count);
        return advanced;
    }

    void ImpostorJobManager::SetMaxInFlightCaptures(const uint32_t max_in_flight)
    {
        if (impl_)
            impl_->max_in_flight_captures = max_in_flight == 0u ? 4u : max_in_flight;
    }

    uint32_t ImpostorJobManager::GetInFlightCaptureCount() const
    {
        return impl_ ? impl_->InFlightCaptureCount() : 0u;
    }

    uint64_t ImpostorJobManager::GetSyncConversionFallbackCount() const
    {
        return impl_ ? impl_->sync_conversion_fallbacks : 0u;
    }

    uint32_t ImpostorJobManager::StepIncremental()
    {
        if (!impl_ || impl_->producer_stopped)
            return 0u;
        ++impl_->work_tick;
        uint32_t advanced = 0u;
        uint32_t used_captures = 0u;
        const uint32_t global_cap = impl_->max_captures_per_step > 0u
            ? impl_->max_captures_per_step : UINT32_MAX;
        const uint32_t in_flight_cap = impl_->max_in_flight_captures > 0u
            ? impl_->max_in_flight_captures : 4u;

        // Stage 1: poll already submitted GPU render work. No queue wait occurs here:
        // only submissions whose render fence is already proven complete convert/publish.
        // Each completed conversion/upload consumes the same bounded work budget as capture.
        for (int i = 0; i < impl_->jobs.GetCount(); ++i)
        {
            if (used_captures >= global_cap)
                break;
            Impl::Job &job = *impl_->jobs[i];
            if (!job.async_pending)
                continue;
            ImpostorStatusReason why = ImpostorStatusReason::None;
            const ImpostorCaptureRenderer::AsyncPollStatus poll = job.renderer
                ? job.renderer->PollCaptureViewToTextures(&why)
                : ImpostorCaptureRenderer::AsyncPollStatus::Failed;
            if (poll == ImpostorCaptureRenderer::AsyncPollStatus::Pending)
                continue;
            ++used_captures;
            impl_->CompleteAsyncView(job, poll, why);
            ++advanced;
        }
        impl_->RefreshActiveSlots(impl_->work_tick);

        const int job_count = impl_->jobs.GetCount();
        if (job_count <= 0)
            return advanced;
        impl_->ActivateWaitingJobs(impl_->work_tick);
        const int start = static_cast<int>(impl_->schedule_cursor % static_cast<uint32_t>(job_count));
        for (int offset = 0; offset < job_count; ++offset)
        {
            if (used_captures >= global_cap
             || impl_->InFlightCaptureCount() >= in_flight_cap)
                break;
            const int index = (start + offset) % job_count;
            Impl::Job &job = *impl_->jobs[index];
            if (!job.active_slot)
                continue;
            if (job.status != ImpostorStatus::Queued && job.status != ImpostorStatus::Capturing)
            {
                job.active_slot = false;
                continue;
            }
            if (job.async_pending)
                continue;

            if (job.request.spec.strategy != ImpostorGenerationStrategy::OnDemand)
            {
                uint32_t local_used = 0u;
                impl_->Advance(job, global_cap - used_captures, local_used);
                used_captures += local_used;
                ++advanced;
                impl_->RefreshActiveSlots(impl_->work_tick);
                continue;
            }

            // Idle/backoff-only on-demand jobs must not allocate a renderer
            // or snapshot resources; pick a due queued direction first.
            int best_idx = impl_->PickNextQueuedView(job);
            if (best_idx < 0)
            {
                job.active_slot = false;
                continue;
            }

            if (job.status == ImpostorStatus::Queued)
            {
                job.renderer = new ImpostorCaptureRenderer(impl_->gc, impl_->scratch_pool);
                ImpostorStatusReason reason = ImpostorStatusReason::None;
                const bool init_ok = (job.request.proxies && job.request.proxies->GetCount() > 0)
                    ? job.renderer->InitializeFromProxies(job.request.spec, *job.request.proxies, &reason)
                    : job.renderer->Initialize(job.request.spec, job.request.model_uri, &reason);
                if (!init_ok)
                {
                    // Failed initialization still consumed the bounded work budget.
                    ++used_captures;
                    impl_->Fail(job, reason);
                    ++advanced;
                    continue;
                }
                SharedPtr<ImpostorSnapshot> building = impl_->InitializeSnapshotResources(job);
                if (!building)
                {
                    ++used_captures;
                    impl_->Fail(job, ImpostorStatusReason::GpuFailed);
                    ++advanced;
                    continue;
                }
                job.building = building;
                job.status = ImpostorStatus::Capturing;
                ++used_captures;
                ++advanced;
                if (used_captures >= global_cap || impl_->InFlightCaptureCount() >= in_flight_cap)
                    continue;
            }

            const uint32_t layer = static_cast<uint32_t>(best_idx);
            // G6 safe publication policy: captures may only append layers that
            // were never published Ready. Never overwrite a published layer in place.
            if (job.building->view_states[best_idx] == ImpostorViewState::Ready)
            {
                job.view_states[best_idx] = ImpostorViewState::Ready;
                continue;
            }
            job.view_states[best_idx] = ImpostorViewState::Capturing;
            job.building->view_states[best_idx] = ImpostorViewState::Capturing;
            ImpostorStatusReason reason = ImpostorStatusReason::None;
            ++job.capture_attempts;
            ++used_captures;
            ++advanced;
            if (!job.renderer->StartCaptureViewToTextures(layer, job.building->channels, &reason))
            {
                impl_->MarkViewFailed(job, best_idx, reason);
                impl_->RefreshActiveSlots(impl_->work_tick);
                continue;
            }
            job.async_pending = true;
            job.async_layer = layer;
        }
        impl_->RefreshActiveSlots(impl_->work_tick);
        impl_->schedule_cursor = static_cast<uint32_t>((start + 1) % job_count);
        return advanced;
    }

    bool ImpostorJobManager::Cancel(const uint64_t job_id)
    {
        if (!impl_)
            return false;
        Impl::Job *job = impl_->FindJob(job_id);
        if (!job)
            return false;
        if (job->status != ImpostorStatus::Queued && job->status != ImpostorStatus::Capturing)
            return false;
        // Cancel is an explicit synchronous boundary: finish any already submitted
        // render before tearing down the renderer/scratch target.
        if (job->async_pending && job->renderer)
        {
            while (job->renderer->HasPendingCaptureView())
            {
                ImpostorStatusReason ignored = ImpostorStatusReason::None;
                const auto poll = job->renderer->PollCaptureViewToTextures(&ignored);
                if (poll != ImpostorCaptureRenderer::AsyncPollStatus::Pending)
                    break;
            }
            job->async_pending = false;
        }
        impl_->CancelJob(*job);
        return true;
    }

    uint32_t ImpostorJobManager::CancelAll()
    {
        if (!impl_)
            return 0u;
        ValueArray<uint64_t> active_ids;
        for (int i = 0; i < impl_->jobs.GetCount(); ++i)
        {
            Impl::Job *job = impl_->jobs[i];
            if (job->status == ImpostorStatus::Queued || job->status == ImpostorStatus::Capturing)
                active_ids.Add(job->id);
        }
        uint32_t count = 0u;
        for (int i = 0; i < active_ids.GetCount(); ++i)
            if (Cancel(active_ids[i]))
                ++count;
        return count;
    }

    bool ImpostorJobManager::Retry(const uint64_t job_id, uint64_t *out_new_job_id, ImpostorStatusReason *out_reason)
    {
        if (out_new_job_id) *out_new_job_id = 0u;
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        if (!impl_)
            return false;
        const Impl::Job *job = impl_->FindJob(job_id);
        if (!job || (job->status != ImpostorStatus::Failed && job->status != ImpostorStatus::Cancelled))
        {
            if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        const uint64_t new_id = Submit(job->request, out_reason);
        if (new_id == 0u)
            return false;
        if (out_new_job_id) *out_new_job_id = new_id;
        return true;
    }

    bool ImpostorJobManager::ReleaseJob(const uint64_t job_id)
    {
        if (!impl_)
            return false;
        for (int i = 0; i < impl_->jobs.GetCount(); ++i)
        {
            Impl::Job *job = impl_->jobs[i];
            if (job->id != job_id)
                continue;
            if (job->status == ImpostorStatus::Queued || job->status == ImpostorStatus::Capturing)
                return false;
            job->snapshot = SharedPtr<ImpostorSnapshot>();
            job->building = SharedPtr<ImpostorSnapshot>();
            job->renderer = nullptr;
            impl_->jobs.DeleteAt(i);
            return true;
        }
        return false;
    }

    uint32_t ImpostorJobManager::PruneFinishedJobs()
    {
        if (!impl_)
            return 0u;
        uint32_t removed = 0u;
        for (int i = impl_->jobs.GetCount() - 1; i >= 0; --i)
        {
            Impl::Job *job = impl_->jobs[i];
            if (job->status == ImpostorStatus::Queued || job->status == ImpostorStatus::Capturing)
                continue;
            job->snapshot = SharedPtr<ImpostorSnapshot>();
            job->building = SharedPtr<ImpostorSnapshot>();
            job->renderer = nullptr;
            impl_->jobs.DeleteAt(i);
            ++removed;
        }
        return removed;
    }

    bool ImpostorJobManager::UnpublishSnapshot(const AnsiString &name)
    {
        if (!impl_)
            return false;
        for (int i = 0; i < impl_->published.GetCount(); ++i)
        {
            if (impl_->published[i]->name == name)
            {
                impl_->published.DeleteAt(i);
                return true;
            }
        }
        return false;
    }

    bool ImpostorJobManager::GetJob(const uint64_t job_id, ImpostorJobInfo &out_info) const
    {
        if (!impl_)
            return false;
        const Impl::Job *job = impl_->FindJob(job_id);
        if (!job)
            return false;
        out_info.job_id = job->id;
        out_info.status = job->status;
        out_info.reason = job->reason;
        out_info.total_views = job->total_views;
        out_info.completed_views = job->completed_views;
        uint32_t requested = 0u;
        uint32_t ready = 0u;
        for (int vi = 0; vi < job->view_states.GetCount(); ++vi)
        {
            if (job->view_states[vi] != ImpostorViewState::Missing)
                ++requested;
            if (job->view_states[vi] == ImpostorViewState::Ready)
                ++ready;
        }
        out_info.requested_views = requested;
        out_info.ready_views = ready;
        out_info.capture_invocations = job->capture_invocations;
        out_info.capture_attempts = job->capture_attempts;
        out_info.source_key = job->source_key;
        out_info.estimated_bytes = job->estimated_bytes;
        out_info.sync_conversion_fallbacks = job->sync_conversion_fallbacks;
        out_info.has_snapshot = job->snapshot && job->snapshot->IsValid();
        return true;
    }

    SharedPtr<ImpostorSnapshot> ImpostorJobManager::AcquireJobSnapshot(const uint64_t job_id) const
    {
        if (!impl_)
            return SharedPtr<ImpostorSnapshot>();
        const Impl::Job *job = impl_->FindJob(job_id);
        if (!job || !job->snapshot || !job->snapshot->IsValid())
            return SharedPtr<ImpostorSnapshot>();
        return job->snapshot;
    }

    SharedPtr<ImpostorSnapshot> ImpostorJobManager::GetPublishedSnapshot(const AnsiString &name) const
    {
        if (!impl_)
            return SharedPtr<ImpostorSnapshot>();
        for (int i = 0; i < impl_->published.GetCount(); ++i)
            if (impl_->published[i]->name == name)
                return impl_->published[i]->snapshot;
        return SharedPtr<ImpostorSnapshot>();
    }

    bool ImpostorJobManager::HasPublishedSnapshot(const AnsiString &name) const
    {
        if (!impl_)
            return false;
        for (int i = 0; i < impl_->published.GetCount(); ++i)
            if (impl_->published[i]->name == name)
                return true;
        return false;
    }

    uint32_t ImpostorJobManager::ActiveJobCount() const
    {
        return impl_ ? impl_->ActiveCount() : 0u;
    }

    uint64_t ImpostorJobManager::ActiveEstimatedBytes() const
    {
        return impl_ ? impl_->ActiveBytes() : 0ull;
    }

    uint64_t ImpostorJobManager::ResidentEstimatedBytes() const
    {
        return impl_ ? impl_->ResidentBytes() : 0ull;
    }
}
