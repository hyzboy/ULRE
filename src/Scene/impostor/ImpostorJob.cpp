#include<hgl/scene/impostor/ImpostorJob.h>

#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/VKTextureOwner.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/RectScope.h>
#include<hgl/math/NumericValidity.h>
#include<hgl/log/Log.h>

DEFINE_LOGGER_MODULE(ImpostorJob)
USE_MODULE_LOGGER(ImpostorJob)

namespace hgl::scene::impostor
{
    ImpostorSnapshot::~ImpostorSnapshot()
    {
        if (borrowed_channels)
        {
            for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
                channels[i] = nullptr;
            return;
        }
        if (!owner)
            return;
        vk::TextureOwner *texture_owner = owner;
        for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
        {
            if (!channels[i])
                continue;
            texture_owner->DestroyOwnedTexture(channels[i]);
            channels[i] = nullptr;
        }
    }

    bool ImpostorSnapshot::HasChannel(const ImpostorChannel channel) const
    {
        const uint32_t index = static_cast<uint32_t>(channel);
        return index < kImpostorChannelCount && channels[index] != nullptr;
    }

    vk::Texture2DArray *ImpostorSnapshot::GetChannelTexture(const ImpostorChannel channel) const
    {
        const uint32_t index = static_cast<uint32_t>(channel);
        return index < kImpostorChannelCount ? channels[index] : nullptr;
    }

    uint64_t ImpostorSnapshot::GetTextureBytes() const
    {
        uint64_t bytes = 0u;
        for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
            if (channels[i])
                bytes += static_cast<uint64_t>(channels[i]->GetWidth()) * channels[i]->GetHeight()
                       * channels[i]->GetLayer() * channels[i]->GetMipLevel() * 4ull;
        return bytes;
    }

    bool ImpostorSnapshot::IsValid() const
    {
        if (snapshot_id == 0u || job_id == 0u || !owner)
            return false;
        if (spec.schema != kImpostorSpecSchema || spec.width == 0u || spec.height == 0u)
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
            vk::Texture2DArray *tex = channels[static_cast<uint32_t>(required[i])];
            if (!tex || tex->GetWidth() != spec.width || tex->GetHeight() != spec.height
             || tex->GetLayer() != static_cast<uint32_t>(view_count)
             || tex->GetMipLevel() == 0u || tex->GetFormat() != PF_RGBA8UN)
                return false;
        }
        vk::Texture2DArray *depth = channels[static_cast<uint32_t>(ImpostorChannel::Depth)];
        if (spec.depth == ImpostorDepthEncoding::Unorm8)
        {
            if (!depth || depth->GetWidth() != spec.width || depth->GetHeight() != spec.height
             || depth->GetLayer() != static_cast<uint32_t>(view_count)
             || depth->GetMipLevel() == 0u || depth->GetFormat() != PF_RGBA8UN)
                return false;
        }
        else if (depth)
            return false;
        return true;
    }

    namespace
    {
        constexpr uint64_t kDefaultTotalBudgetBytes = 256ull * 1024ull * 1024ull;
        constexpr uint32_t kDefaultMaxActiveJobs = 4u;
        constexpr uint32_t kMaxViewsPerStep = 64u;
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
            uint64_t estimated_bytes = 0u;
            ImpostorViewLayout layout;
            AutoDelete<ImpostorCaptureRenderer> renderer;
            ImpostorCaptureData capture;
            SharedPtr<ImpostorSnapshot> snapshot;
        };

        struct Published
        {
            AnsiString name;
            SharedPtr<ImpostorSnapshot> snapshot;
        };

        GraphicsContext *gc = nullptr;
        scene::TextureManager *tm = nullptr;
        ManagedArray<Job> jobs;
        ManagedArray<Published> published;
        uint64_t next_job_id = 1u;
        uint64_t next_snapshot_id = 1u;
        uint64_t total_budget_bytes = kDefaultTotalBudgetBytes;
        uint32_t max_active_jobs = kDefaultMaxActiveJobs;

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

        uint32_t ActiveCount() const
        {
            uint32_t count = 0u;
            for (int i = 0; i < jobs.GetCount(); ++i)
            {
                const ImpostorStatus state = jobs[i]->status;
                if (state == ImpostorStatus::Queued || state == ImpostorStatus::Capturing)
                    ++count;
            }
            return count;
        }

        void Fail(Job &job, const ImpostorStatusReason why)
        {
            job.status = ImpostorStatus::Failed;
            job.reason = why;
            job.capture = ImpostorCaptureData();
            job.renderer = nullptr;
        }

        void CancelJob(Job &job)
        {
            job.status = ImpostorStatus::Cancelled;
            job.reason = ImpostorStatusReason::Cancelled;
            job.capture = ImpostorCaptureData();
            job.renderer = nullptr;
        }

        void Publish(Job &job, SharedPtr<ImpostorSnapshot> snapshot)
        {
            job.snapshot = snapshot;
            job.status = ImpostorStatus::Ready;
            job.reason = ImpostorStatusReason::None;
            job.capture = ImpostorCaptureData();
            job.renderer = nullptr;

            for (int i = 0; i < published.GetCount(); ++i)
            {
                if (published[i]->name == job.request.spec.name)
                {
                    published[i]->snapshot = snapshot;
                    return;
                }
            }
            Published *entry = published.Create();
            entry->name = job.request.spec.name;
            entry->snapshot = snapshot;
        }

        SharedPtr<ImpostorSnapshot> UploadSnapshot(Job &job)
        {
            if (!tm || !job.renderer)
                return SharedPtr<ImpostorSnapshot>();

            ImpostorCaptureData &data = job.capture;
            const int view_count = data.layout.views.GetCount();
            if (view_count <= 0)
                return SharedPtr<ImpostorSnapshot>();
            const ImpostorChannel channels[] = {
                ImpostorChannel::ShadedColor,
                ImpostorChannel::BaseColor,
                ImpostorChannel::Normal,
                ImpostorChannel::Material,
                ImpostorChannel::Emissive,
            };
            const uint32_t channel_count = data.spec.mode == ImpostorMaterialMode::PBRSurface ? 5u : 1u;

            SharedPtr<ImpostorSnapshot> snapshot(new ImpostorSnapshot());
            snapshot->snapshot_id = next_snapshot_id++;
            snapshot->job_id = job.id;
            snapshot->spec = job.request.spec;
            snapshot->layout = data.layout;
            snapshot->framings = data.framings;
            snapshot->bounds = job.renderer->GetBounds();
            snapshot->resolved_model_path = job.renderer->GetResolvedModelPath();
            snapshot->owner = tm;

            auto upload = [&](const ImpostorChannel channel, const uint32_t channel_index) -> bool
            {
                const ImpostorChannelImage *first = data.GetChannel(channel, 0u);
                if (!first || !first->IsValid())
                    return false;
                AnsiString array_name = "Impostor_";
                array_name += job.request.spec.name;
                array_name += "_" + AnsiString::numberOf(static_cast<int>(job.id));
                array_name += "_" + AnsiString(GetImpostorChannelName(channel));
                vk::Texture2DArray *array = tm->CreateTexture2DArray(
                    array_name, data.spec.width, data.spec.height,
                    static_cast<uint32_t>(view_count), PF_RGBA8UN, 1u);
                if (!array)
                    return false;
                snapshot->channels[static_cast<uint32_t>(channel)] = array;

                RectScope2ui scope;
                scope.Width = data.spec.width;
                scope.Height = data.spec.height;
                const VkDeviceSize layer_bytes = static_cast<VkDeviceSize>(data.spec.width) * data.spec.height * 4ull;
                for (int layer = 0; layer < view_count; ++layer)
                {
                    const ImpostorChannelImage *image = data.GetChannel(channel, static_cast<uint32_t>(layer));
                    if (!image || !image->IsValid())
                        return false;
                    vk::BufferAutoDelete<vk::Buffer> staging(
                        tm->CreateTransferSourceBuffer(layer_bytes, image->rgba.GetData()));
                    if (!staging)
                        return false;
                    if (!tm->ChangeTexture2DArray(array, staging, scope, static_cast<uint32_t>(layer), 1u,
                                                  VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                                                  VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT))
                        return false;
                }
                array->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                (void)channel_index;
                return true;
            };

            for (uint32_t i = 0u; i < channel_count; ++i)
            {
                if (!upload(channels[i], i))
                    return SharedPtr<ImpostorSnapshot>();
            }
            if (data.spec.depth == ImpostorDepthEncoding::Unorm8)
            {
                if (!upload(ImpostorChannel::Depth, 5u))
                    return SharedPtr<ImpostorSnapshot>();
            }
            if (!snapshot->IsValid())
                return SharedPtr<ImpostorSnapshot>();
            return snapshot;
        }

        bool Advance(Job &job)
        {
            if (job.status == ImpostorStatus::Queued)
            {
                job.renderer = new ImpostorCaptureRenderer(gc);
                ImpostorStatusReason reason = ImpostorStatusReason::None;
                if (!job.renderer->Initialize(job.request.spec, job.request.model_uri, &reason))
                {
                    Fail(job, reason);
                    return false;
                }
                if (!InitializeImpostorCaptureData(job.request.spec, job.layout, job.capture))
                {
                    Fail(job, ImpostorStatusReason::GpuFailed);
                    return false;
                }
                job.capture.model_uri = job.request.model_uri;
                job.capture.resolved_model_path = job.renderer->GetResolvedModelPath();
                job.status = ImpostorStatus::Capturing;
            }
            if (job.status != ImpostorStatus::Capturing)
                return false;

            const uint32_t remaining = job.total_views - job.completed_views;
            uint32_t count = job.request.views_per_step;
            if (count == 0u || count > remaining)
                count = remaining;
            for (uint32_t i = 0u; i < count; ++i)
            {
                ImpostorStatusReason reason = ImpostorStatusReason::None;
                if (!job.renderer->CaptureView(job.completed_views, job.capture, &reason))
                {
                    Fail(job, reason);
                    return false;
                }
                ++job.completed_views;
            }
            if (job.completed_views >= job.total_views)
            {
                SharedPtr<ImpostorSnapshot> snapshot = UploadSnapshot(job);
                if (!snapshot)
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
            if (spec.schema != kImpostorSpecSchema || spec.name.IsEmpty() || request.model_uri.IsEmpty()
             || spec.width == 0u || spec.height == 0u || spec.width > 4096u || spec.height > 4096u
             || !hgl::math::IsFiniteValue(spec.alpha_cutoff)
             || (spec.mode != ImpostorMaterialMode::FixedColor && spec.mode != ImpostorMaterialMode::PBRSurface)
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
            const uint32_t channel_count = (spec.mode == ImpostorMaterialMode::PBRSurface ? 5u : 1u)
                                         + (spec.depth == ImpostorDepthEncoding::Unorm8 ? 1u : 0u);
            estimated_bytes = static_cast<uint64_t>(spec.width) * spec.height * 4ull
                            * static_cast<uint64_t>(layout.views.GetCount())
                            * static_cast<uint64_t>(channel_count);
            if (estimated_bytes > request.max_bytes || estimated_bytes > total_budget_bytes
             || ActiveBytes() > total_budget_bytes - estimated_bytes)
            {
                if (reason) *reason = ImpostorStatusReason::OutOfMemory;
                return false;
            }
            if (ActiveCount() >= max_active_jobs)
            {
                if (reason) *reason = ImpostorStatusReason::OutOfMemory;
                return false;
            }
            return true;
        }
    };

    ImpostorJobManager::ImpostorJobManager(GraphicsContext *gc)
        : impl_(new Impl())
    {
        impl_->gc = gc;
        if (gc)
            impl_->tm = gc->GetTextureManager();
    }

    ImpostorJobManager::~ImpostorJobManager()
    {
        Shutdown();
    }

    void ImpostorJobManager::Shutdown()
    {
        if (!impl_)
            return;
        for (int i = 0; i < impl_->jobs.GetCount(); ++i)
        {
            Impl::Job *job = impl_->jobs[i];
            if (job->status == ImpostorStatus::Queued || job->status == ImpostorStatus::Capturing)
                impl_->CancelJob(*job);
            job->capture = ImpostorCaptureData();
            job->renderer = nullptr;
        }
        if (impl_->gc)
            if (vk::Device *device = impl_->gc->GetDevice())
                device->WaitIdle();
        impl_->published.ClearAndDeallocate();
        impl_->jobs.ClearAndDeallocate();
    }

    void ImpostorJobManager::SetBudget(const uint64_t max_total_bytes, const uint32_t max_active_jobs)
    {
        if (!impl_)
            return;
        impl_->total_budget_bytes = max_total_bytes;
        impl_->max_active_jobs = max_active_jobs;
    }

    uint64_t ImpostorJobManager::Submit(const ImpostorJobRequest &request, ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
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
        job->estimated_bytes = estimated_bytes;
        return job->id;
    }

    uint32_t ImpostorJobManager::Step()
    {
        if (!impl_)
            return 0u;
        uint32_t advanced = 0u;
        for (int i = 0; i < impl_->jobs.GetCount(); ++i)
        {
            Impl::Job *job = impl_->jobs[i];
            if (job->status != ImpostorStatus::Queued && job->status != ImpostorStatus::Capturing)
                continue;
            impl_->Advance(*job);
            ++advanced;
        }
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
        impl_->CancelJob(*job);
        return true;
    }

    uint32_t ImpostorJobManager::CancelAll()
    {
        if (!impl_)
            return 0u;
        uint32_t count = 0u;
        for (int i = 0; i < impl_->jobs.GetCount(); ++i)
        {
            Impl::Job *job = impl_->jobs[i];
            if (job->status != ImpostorStatus::Queued && job->status != ImpostorStatus::Capturing)
                continue;
            impl_->CancelJob(*job);
            ++count;
        }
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
        out_info.estimated_bytes = job->estimated_bytes;
        out_info.has_snapshot = job->snapshot && job->snapshot->IsValid();
        return true;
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
}
