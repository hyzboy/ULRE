#include<hgl/scene/module/TextureCandidateUpload.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/VKImageView.h>
#include<hgl/render/vulkan/VKImageCreateInfo.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VKSemaphore.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/render/vulkan/ResourceIdentity.h>
#include<hgl/render/vulkan/VKResourceUseSet.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/type/MemoryUtil.h>

namespace hgl::scene
{
// ── 生产载荷（TextureManager 独占；定义在模块实现内，对外不透明）─────────────

struct TextureCandidateUpload
{
    uint64_t id = 0;
    TextureCandidateTransactionCore core;

    ::hgl::render::vulkan::Texture2DArray *target = nullptr;
    ::hgl::render::vulkan::Texture2DArray *candidate = nullptr;
    ::hgl::render::vulkan::Buffer *staging = nullptr;
    ::hgl::render::vulkan::TextureCmdBuffer *cmd_buf = nullptr;

    ValueArray<uint8_t> cpu_snapshot;
    ::hgl::render::vulkan::SubmissionEvidence evidence;
    bool has_evidence = false;
    bool completion_report_logged = false;

    VkDeviceSize cpu_bytes = 0;
    VkDeviceSize staging_bytes = 0;
    VkDeviceSize image_bytes = 0;

    TextureCandidatePublishFn publish_hook = nullptr;
    void *publish_user = nullptr;
};

TextureCandidateUpload *TextureManager::FindCandidateUpload(const uint64_t id) const
{
    if(id == 0)
        return nullptr;

    for(int i = 0; i < candidate_uploads_.GetCount(); ++i)
    {
        TextureCandidateUpload *upload = candidate_uploads_[i];
        if(upload && upload->id == id)
            return upload;
    }
    return nullptr;
}

TextureCandidateUpload *TextureManager::FindActiveCandidateUpload(const ::hgl::render::vulkan::Texture2DArray *target) const
{
    if(!target)
        return nullptr;

    for(int i = 0; i < candidate_uploads_.GetCount(); ++i)
    {
        TextureCandidateUpload *upload = candidate_uploads_[i];
        if(!upload || upload->target != target)
            continue;

        const TextureCandidateState state = upload->core.GetState();
        if(state == TextureCandidateState::Prepared
           || state == TextureCandidateState::Submitted
           || state == TextureCandidateState::Complete
           || state == TextureCandidateState::Quarantined)
            return upload;
    }
    return nullptr;
}

void TextureManager::DestroyCandidateTexture(::hgl::render::vulkan::Texture2DArray *candidate)
{
    if(!candidate)
        return;

    ReleaseTextureIdentity(candidate);
    delete candidate;
}

void TextureManager::ReleaseCandidateUploadData(TextureCandidateUpload &upload,const bool release_image,const char *reason)
{
    (void)reason;

    upload.has_evidence = false;
    upload.evidence.Release();

    if(upload.staging)
    {
        if(candidate_upload_used_bytes_ >= upload.staging_bytes)
            candidate_upload_used_bytes_ -= upload.staging_bytes;
        else
            candidate_upload_used_bytes_ = 0;
        upload.staging_bytes = 0;

        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(upload.staging);
        upload.staging = nullptr;
    }

    if(upload.cmd_buf)
    {
        delete upload.cmd_buf;
        upload.cmd_buf = nullptr;
    }

    if(upload.cpu_bytes != 0)
    {
        if(candidate_upload_used_bytes_ >= upload.cpu_bytes)
            candidate_upload_used_bytes_ -= upload.cpu_bytes;
        else
            candidate_upload_used_bytes_ = 0;
        upload.cpu_bytes = 0;
    }
    upload.cpu_snapshot.ClearAndDeallocate();

    if(release_image && upload.candidate)
    {
        if(candidate_upload_used_bytes_ >= upload.image_bytes)
            candidate_upload_used_bytes_ -= upload.image_bytes;
        else
            candidate_upload_used_bytes_ = 0;
        upload.image_bytes = 0;

        DestroyCandidateTexture(upload.candidate);
        upload.candidate = nullptr;
    }
}

void TextureManager::ReleaseAllCandidateUploads(const char *reason)
{
    for(int i = candidate_uploads_.GetCount() - 1; i >= 0; --i)
    {
        TextureCandidateUpload *upload = candidate_uploads_[i];
        if(!upload)
            continue;

        ReleaseCandidateUploadData(*upload,true,reason);
        delete upload;
    }

    candidate_uploads_.Clear();
    candidate_upload_used_bytes_ = 0;

    while(!program_texture_arrays_.IsEmpty())
        ReleaseProgramTextureArrayState(program_texture_arrays_[program_texture_arrays_.GetCount() - 1]);
}

bool TextureManager::CreateCandidateTexture2DArrayForUpdate(const TextureCandidateImageSpec &spec,
                                                             const VkImageAspectFlags aspect,
                                                             ::hgl::render::vulkan::Texture2DArray *&out_texture,
                                                             const char *&out_reason)
{
    out_texture = nullptr;
    out_reason = "unknown";

    if(!AdmissionsAllowed("TextureManager::BeginTextureCandidateUpload"))
    {
        out_reason = "admissions-closed";
        return false;
    }

    ::hgl::render::vulkan::Device *device = GetDevice();
    if(!device || GetVkDevice() == VK_NULL_HANDLE)
    {
        out_reason = "no-device";
        return false;
    }

    if(aspect == 0 || !::hgl::render::vulkan::CheckVulkanFormat(spec.format))
    {
        out_reason = "invalid-image-spec";
        return false;
    }

    ::hgl::render::vulkan::TextureCreateInfo *tci =
        new ::hgl::render::vulkan::TextureCreateInfo(spec.format,hgl::U8String((const u8char *)u8"TextureCandidateUpdate"));

    if(!tci)
    {
        out_reason = "allocation-failed";
        return false;
    }

    tci->type = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    tci->extent.width  = spec.width;
    tci->extent.height = spec.height;
    tci->extent.depth  = spec.layers;
    tci->origin_mipmaps = spec.mip_levels;
    tci->target_mipmaps = spec.mip_levels;
    tci->aspect = aspect;
    tci->tiling = ::hgl::render::vulkan::ImageTiling::Optimal;
    tci->image_layout = VK_IMAGE_LAYOUT_UNDEFINED;
    tci->usage = ::hgl::render::vulkan::ImageUsageFlagBits::eTransferDst
               | ::hgl::render::vulkan::ImageUsageFlagBits::eSampled;

    ::hgl::render::vulkan::Image2DArrayCreateInfo ici(
        tci->usage,tci->tiling,tci->format,tci->extent,tci->target_mipmaps);
    tci->image = CreateImage(&ici);

    if(!tci->image)
    {
        Clear(tci);
        out_reason = "image-create-failed";
        return false;
    }

    tci->memory = device->CreateMemory(tci->image,
        ::hgl::render::vulkan::MemoryPropertyFlagBits::eDeviceLocal,
        ::hgl::render::vulkan::ObjectNameBuilder("TextureCandidateMemory"));

    if(!tci->memory)
    {
        Clear(tci);
        out_reason = "image-memory-create-failed";
        return false;
    }

    tci->image_view = ::hgl::render::vulkan::CreateImageView2DArray(
        GetVkDevice(),tci->format,tci->extent,tci->target_mipmaps,tci->aspect,tci->image);

    if(!tci->image_view)
    {
        Clear(tci);
        out_reason = "image-view-create-failed";
        return false;
    }

    ::hgl::render::vulkan::TextureData *tex_data = new ::hgl::render::vulkan::TextureData(tci);
    ::hgl::render::vulkan::Texture2DArray *candidate =
        new ::hgl::render::vulkan::Texture2DArray(this,AcquireID(),tex_data);

    // TextureData 已接管 image/memory/image_view；这里只释放 tci 外壳。
    delete tci;

    if(!candidate)
    {
        out_reason = "candidate-texture-create-failed";
        return false;
    }

    candidate->SetImageLayout(VK_IMAGE_LAYOUT_UNDEFINED);
    for(uint32_t mip = 0; mip < spec.mip_levels; ++mip)
        for(uint32_t layer = 0; layer < spec.layers; ++layer)
            candidate->SetSubresourceLayout(mip,layer,VK_IMAGE_LAYOUT_UNDEFINED);

    if(!RegisterTextureIdentity(candidate).IsValid())
    {
        delete candidate;
        out_reason = "candidate-identity-registration-failed";
        return false;
    }

    out_texture = candidate;
    out_reason = "ok";
    return true;
}

uint64_t TextureManager::BeginTextureCandidateUpload(::hgl::render::vulkan::Texture2DArray *target,
                                                     const void *pixels,
                                                     const uint64_t bytes,
                                                     const uint64_t expected_base_revision,
                                                     const TextureCandidatePublishFn publish_hook,
                                                     void *publish_user,
                                                     const char *reason)
{
    (void)reason;

    if(!AdmissionsAllowed("TextureManager::BeginTextureCandidateUpload"))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：准入门已关闭");
        return 0;
    }

    if(!target || !pixels || bytes == 0)
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：参数非法 target={:p} pixels={:p} bytes={}",
                   static_cast<void *>(target),pixels,bytes);
        return 0;
    }

    if(!texture_set.Contains(target))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：目标纹理不由本管理器持有");
        return 0;
    }

    if(!texture_queue || !GetDevice() || !GetPhyDevice())
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：传输队列或设备未就绪");
        return 0;
    }

    if(FindActiveCandidateUpload(target))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：目标纹理已有在途/隔离候选（按逻辑纹理串行化）");
        return 0;
    }

    if(expected_base_revision != target->GetContentRevision())
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：基准修订过期 expected={} current={}",
                   expected_base_revision,target->GetContentRevision());
        return 0;
    }

    TextureCandidateImageSpec spec;
    spec.width      = target->GetWidth();
    spec.height     = target->GetHeight();
    spec.layers     = target->GetLayer();
    spec.mip_levels = target->GetMipLevel();
    spec.format     = target->GetFormat();

    if(!CheckTextureFormatSupport(spec.format))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：目标格式不支持采样");
        return 0;
    }

    const VkDeviceSize estimate = (bytes > (~0ull) / 3) ? ~0ull : static_cast<VkDeviceSize>(bytes) * 3;
    if(candidate_upload_budget_bytes_ != ~0ull)
    {
        if(candidate_upload_used_bytes_ > candidate_upload_budget_bytes_
           || estimate > candidate_upload_budget_bytes_ - candidate_upload_used_bytes_)
        {
            MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：候选预算不足 used={} budget={} estimate={}",
                       candidate_upload_used_bytes_,candidate_upload_budget_bytes_,estimate);
            return 0;
        }
    }

    TextureCandidateUpload *upload = new TextureCandidateUpload();
    upload->id = next_candidate_upload_id_++;
    upload->target = target;
    upload->publish_hook = publish_hook;
    upload->publish_user = publish_user;

    const char *core_reason = nullptr;
    if(!upload->core.Prepare(spec,target->GetUniqueID(),expected_base_revision,bytes,&core_reason))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 候选事务准备失败 id={} reason={}",
                   static_cast<unsigned long long>(upload->id),core_reason?core_reason:"unknown");
        delete upload;
        return 0;
    }

    // 1) 受管 CPU 候选快照拷贝（与调用方像素缓冲解耦）。
    if(!upload->cpu_snapshot.Resize(static_cast<int>(bytes)))
    {
        delete upload;
        return 0;
    }
    memcpy(upload->cpu_snapshot.GetData(),pixels,static_cast<size_t>(bytes));
    upload->cpu_bytes = bytes;
    candidate_upload_used_bytes_ += upload->cpu_bytes;

    // 2) 受管 staging（transfer src），拷贝自同一个受管快照。
    upload->staging = CreateTransferSourceBuffer(static_cast<VkDeviceSize>(bytes),upload->cpu_snapshot.GetData());
    if(!upload->staging)
    {
        MLogErrorF(SceneModule,"[TextureCandidate] staging 创建失败 id={} bytes={}",
                   static_cast<unsigned long long>(upload->id),bytes);
        ReleaseCandidateUploadData(*upload,true,"staging-create-failed");
        delete upload;
        return 0;
    }
    upload->staging_bytes = upload->staging->GetBufferSize();
    if(upload->staging_bytes == 0)
        upload->staging_bytes = bytes;
    candidate_upload_used_bytes_ += upload->staging_bytes;

    // 3) 同规格候选图像（独立分配，旧图完全不参与）。
    const char *image_reason = nullptr;
    if(!CreateCandidateTexture2DArrayForUpdate(spec,target->GetAspect(),upload->candidate,image_reason))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 候选图像创建失败 id={} reason={}",
                   static_cast<unsigned long long>(upload->id),image_reason?image_reason:"unknown");
        ReleaseCandidateUploadData(*upload,true,"candidate-image-create-failed");
        delete upload;
        return 0;
    }

    upload->image_bytes = upload->candidate->GetMemory()
        ? upload->candidate->GetMemory()->GetSize()
        : bytes;

    if(candidate_upload_budget_bytes_ != ~0ull)
    {
        if(candidate_upload_used_bytes_ > candidate_upload_budget_bytes_
           || upload->image_bytes > candidate_upload_budget_bytes_ - candidate_upload_used_bytes_)
        {
            MLogErrorF(SceneModule,"[TextureCandidate] 拒绝：候选图像超出预算 id={} used={} image={} budget={}",
                       static_cast<unsigned long long>(upload->id),candidate_upload_used_bytes_,
                       upload->image_bytes,candidate_upload_budget_bytes_);
            upload->image_bytes = 0; // 尚未计入 used
            ReleaseCandidateUploadData(*upload,true,"candidate-budget-exceeded");
            delete upload;
            return 0;
        }
    }
    candidate_upload_used_bytes_ += upload->image_bytes;

    // 4) 专用命令缓冲：只在候选图上录制，一次性用途集合。
    upload->cmd_buf = GetDevice()->CreateTextureCommandBuffer(
        ::hgl::render::vulkan::ObjectNameBuilder("TextureCandidateUpdate"));
    if(!upload->cmd_buf)
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 命令缓冲创建失败 id={}",
                   static_cast<unsigned long long>(upload->id));
        ReleaseCandidateUploadData(*upload,true,"cmd-buffer-create-failed");
        delete upload;
        return 0;
    }
    upload->cmd_buf->SetUseLabel("TextureCandidateUpload");
    upload->cmd_buf->SetUseResubmittable(false);

    candidate_uploads_.Add(upload);

    MLogInfoF(SceneModule,"[TextureCandidate] 已准备 id={} target_uid={} base_rev={} spec={}x{}x{} mips={} bytes={}",
              static_cast<unsigned long long>(upload->id),
              static_cast<unsigned long long>(upload->core.GetTargetUniqueID()),
              static_cast<unsigned long long>(upload->core.GetBaseContentRevision()),
              spec.width,spec.height,spec.layers,spec.mip_levels,
              static_cast<unsigned long long>(bytes));

    return upload->id;
}

TextureCandidateSubmitOutcome TextureManager::SubmitTextureCandidateUpload(const uint64_t upload_id,const char **out_reason)
{
    TextureCandidateUpload *upload = FindCandidateUpload(upload_id);
    if(!upload)
    {
        if(out_reason) *out_reason = "unknown-upload-id";
        return TextureCandidateSubmitOutcome::Rejected;
    }

    if(upload->core.GetState() != TextureCandidateState::Prepared)
    {
        if(out_reason) *out_reason = "state-not-prepared";
        MLogErrorF(SceneModule,"[TextureCandidate] 提交拒绝 id={} state={}",
                   static_cast<unsigned long long>(upload_id),
                   GetTextureCandidateStateName(upload->core.GetState()));
        return TextureCandidateSubmitOutcome::Rejected;
    }

    auto discard_before_submit = [this,upload,out_reason,upload_id](const char *reason)
    {
        const char *why = reason ? reason : "pre-submit-invalid";

        if(upload->cmd_buf)
        {
            const ::hgl::render::vulkan::ResourceUseSetState use_state = upload->cmd_buf->GetUseSet().GetState();
            if(use_state == ::hgl::render::vulkan::ResourceUseSetState::Recording
               || use_state == ::hgl::render::vulkan::ResourceUseSetState::Recorded)
            {
                const ::hgl::render::vulkan::FrameDiag req = upload->cmd_buf->RequestUseDiscard(why);
                if(req.Ok())
                    (void)upload->cmd_buf->ConfirmUseDiscard(why);
            }
        }

        const char *core_reason = nullptr;
        upload->core.MarkDiscarded(why,&core_reason);
        ReleaseCandidateUploadData(*upload,true,why);
        ClearProgramTexturePendingUpload(upload_id);
        if(out_reason) *out_reason = core_reason ? core_reason : why;
        return TextureCandidateSubmitOutcome::DeterministicNotSubmitted;
    };

    if(!texture_set.Contains(upload->target))
        return discard_before_submit("target-retired-before-submit");

    if(upload->target->GetUniqueID() != upload->core.GetTargetUniqueID())
        return discard_before_submit("target-identity-changed-before-submit");

    TextureCandidateImageSpec current_spec;
    current_spec.width = upload->target->GetWidth();
    current_spec.height = upload->target->GetHeight();
    current_spec.layers = upload->target->GetLayer();
    current_spec.mip_levels = upload->target->GetMipLevel();
    current_spec.format = upload->target->GetFormat();

    if(current_spec != upload->core.GetSpec())
        return discard_before_submit("target-spec-changed-before-submit");

    if(upload->target->GetContentRevision() != upload->core.GetBaseContentRevision())
        return discard_before_submit("stale-base-revision-before-submit");

    if(!upload->cmd_buf || !upload->staging || !upload->candidate)
        return discard_before_submit("missing-artifacts");

    if(!upload->cmd_buf->Begin())
    {
        MLogErrorF(SceneModule,"[TextureCandidate] Begin 失败 id={}",
                   static_cast<unsigned long long>(upload_id));
        return discard_before_submit("candidate-begin-failed");
    }

    const ::hgl::render::vulkan::ResourceIdentity staging_key = upload->staging->GetResourceIdentity();
    const ::hgl::render::vulkan::ResourceIdentity candidate_key =
        ::hgl::render::vulkan::MakeResourceIdentity(upload->candidate->GetHandle());

    if(!::hgl::render::vulkan::IsUsableResourceIdentity(staging_key)
       || !::hgl::render::vulkan::IsUsableResourceIdentity(candidate_key))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 资源身份无效 id={}",static_cast<unsigned long long>(upload_id));
        return discard_before_submit("invalid-resource-identity");
    }

    ::hgl::render::vulkan::ResourceLease staging_lease;
    const ::hgl::render::vulkan::FrameDiag staging_diag =
        upload->cmd_buf->RecordResourceUse(staging_key,::hgl::render::vulkan::ResourceUsage::Read,staging_lease);
    if(!staging_diag.Ok())
    {
        MLogErrorF(SceneModule,"[TextureCandidate] staging 用途登记被拒 id={} reason={}",
                   static_cast<unsigned long long>(upload_id),staging_diag.reason?staging_diag.reason:"");
        return discard_before_submit("staging-use-rejected");
    }

    ::hgl::render::vulkan::ResourceLease candidate_lease;
    const ::hgl::render::vulkan::ResourceIdentity copy_deps[1] = { staging_key };
    const ::hgl::render::vulkan::FrameDiag candidate_diag =
        upload->cmd_buf->RecordResourceUseWithDeps(candidate_key,::hgl::render::vulkan::ResourceUsage::Write,
                                                   copy_deps,1u,candidate_lease);
    if(!candidate_diag.Ok())
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 候选图用途登记被拒 id={} reason={}",
                   static_cast<unsigned long long>(upload_id),candidate_diag.reason?candidate_diag.reason:"");
        return discard_before_submit("candidate-use-rejected");
    }

    // 宿主写入的 staging 对 COPY 读可见（显式 host write 依赖）。
    upload->cmd_buf->BufferMemoryBarrier2(upload->staging->GetBuffer(),
        VK_PIPELINE_STAGE_2_HOST_BIT,VK_PIPELINE_STAGE_2_COPY_BIT,
        VK_ACCESS_2_HOST_WRITE_BIT,VK_ACCESS_2_TRANSFER_READ_BIT,
        0,upload->staging->GetBufferSize());

    const ValueArray<TextureCandidateSubresource> &subresources = upload->core.GetSubresources();
    const VkImage candidate_image = upload->candidate->GetImage();
    const VkImageAspectFlags candidate_aspect = upload->candidate->GetAspect();

    for(int i = 0; i < subresources.GetCount(); ++i)
    {
        const TextureCandidateSubresource &sub = subresources[i];

        VkImageSubresourceRange range{};
        range.aspectMask = candidate_aspect;
        range.baseMipLevel = sub.mip;
        range.levelCount = 1;
        range.baseArrayLayer = sub.layer;
        range.layerCount = 1;

        const VkImageLayout old_layout = upload->core.GetLayout().Get(sub.mip,sub.layer);

        upload->cmd_buf->ImageMemoryBarrier2(candidate_image,
            VK_PIPELINE_STAGE_2_NONE,VK_PIPELINE_STAGE_2_COPY_BIT,
            VK_ACCESS_2_NONE,VK_ACCESS_2_TRANSFER_WRITE_BIT,
            old_layout,VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,range);

        VkBufferImageCopy bic{};
        bic.bufferOffset = sub.offset;
        bic.bufferRowLength = 0;
        bic.bufferImageHeight = 0;
        bic.imageSubresource.aspectMask = candidate_aspect;
        bic.imageSubresource.mipLevel = sub.mip;
        bic.imageSubresource.baseArrayLayer = sub.layer;
        bic.imageSubresource.layerCount = 1;
        bic.imageOffset = {0,0,0};
        bic.imageExtent = {sub.extent.width,sub.extent.height,1};

        upload->cmd_buf->CopyBufferToImage(upload->staging->GetBuffer(),candidate_image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,1,&bic);

        upload->cmd_buf->ImageMemoryBarrier2(candidate_image,
            VK_PIPELINE_STAGE_2_COPY_BIT,VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,range);
    }

    if(!upload->cmd_buf->End())
    {
        MLogErrorF(SceneModule,"[TextureCandidate] End 失败 id={}",static_cast<unsigned long long>(upload_id));
        return discard_before_submit("candidate-end-failed");
    }

    // 跨队列依赖：若上传队列已经发布过 timeline lane 值，则先等待该值再执行候选拷贝。
    ::hgl::render::vulkan::Semaphore *lane_sem = upload_queue ? upload_queue->GetUploadLane() : nullptr;
    const uint64_t lane_value = upload_queue ? upload_queue->GetUploadLaneValue() : 0;
    ::hgl::render::vulkan::SemaphoreSubmit lane_wait = ::hgl::render::vulkan::SemaphoreSubmit::Wait(
        lane_sem,lane_value,VK_PIPELINE_STAGE_2_COPY_BIT);
    const bool wait_lane = (lane_sem != nullptr && lane_value != 0);

    const ::hgl::render::vulkan::SubmitResult submit_result = texture_queue->SubmitDetailed(
        upload->cmd_buf,wait_lane ? &lane_wait : nullptr,wait_lane ? 1u : 0u,nullptr,0u);

    if(submit_result.IsSubmitted())
    {
        upload->core.BindSubmitResult(submit_result);

        ::hgl::render::vulkan::Device *device = GetDevice();
        ::hgl::render::vulkan::SubmissionTracker *tracker = device ? device->GetSubmissionTracker() : nullptr;
        if(!tracker || !tracker->AcquireEvidence(submit_result.token,&upload->evidence))
        {
            // 驱动已受理但无法取得可租证据：绝不猜测完成，立即隔离。
            MLogErrorF(SceneModule,"[TextureCandidate] 提交成功但证据租约不可得，候选隔离 id={} serial={}",
                       static_cast<unsigned long long>(upload_id),
                       static_cast<unsigned long long>(submit_result.token.submit_serial));
            upload->has_evidence = false;
            upload->core.ApplyCompletionQuery(::hgl::render::vulkan::SubmissionQueryResult::Error);
            if(out_reason) *out_reason = upload->core.GetReason();
            return TextureCandidateSubmitOutcome::Quarantined;
        }
        upload->has_evidence = true;

        for(int i = 0; i < subresources.GetCount(); ++i)
        {
            const TextureCandidateSubresource &sub = subresources[i];
            upload->candidate->SetSubresourceLayout(sub.mip,sub.layer,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
        }
        upload->candidate->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);

        MLogInfoF(SceneModule,"[TextureCandidate] 已提交 id={} queue={} serial={} fence={}",
                  static_cast<unsigned long long>(upload_id),
                  static_cast<unsigned long long>(submit_result.token.queue_instance),
                  static_cast<unsigned long long>(submit_result.token.submit_serial),
                  static_cast<unsigned long long>(submit_result.token.fence_index));

        if(out_reason) *out_reason = upload->core.GetReason();
        return TextureCandidateSubmitOutcome::Submitted;
    }

    upload->core.BindSubmitResult(submit_result);

    if(submit_result.IsDeterministicNotSubmitted())
    {
        if(upload->cmd_buf)
        {
            const ::hgl::render::vulkan::FrameDiag req = upload->cmd_buf->RequestUseDiscard(submit_result.reason);
            if(!req.Ok())
            {
                MLogErrorF(SceneModule,"[TextureCandidate] 未提交丢弃请求失败 id={} reason={}",
                           static_cast<unsigned long long>(upload_id),req.reason?req.reason:"");
            }
            else
            {
                const ::hgl::render::vulkan::FrameDiag conf = upload->cmd_buf->ConfirmUseDiscard(submit_result.reason);
                if(!conf.Ok())
                {
                    MLogErrorF(SceneModule,"[TextureCandidate] 未提交丢弃确认失败 id={} reason={}",
                               static_cast<unsigned long long>(upload_id),conf.reason?conf.reason:"");
                }
            }
        }

        MLogInfoF(SceneModule,"[TextureCandidate] 确定性未提交，候选已丢弃 id={} reason={}",
                  static_cast<unsigned long long>(upload_id),
                  submit_result.reason?submit_result.reason:"not-submitted");

        ReleaseCandidateUploadData(*upload,true,"deterministic-not-submitted");
        ClearProgramTexturePendingUpload(upload_id);
        if(out_reason) *out_reason = upload->core.GetReason();
        return TextureCandidateSubmitOutcome::DeterministicNotSubmitted;
    }

    // Failed / Unknown：可能已发出 ⇒ 保留并隔离候选、staging 与命令缓冲；旧图仍可读。
    MLogErrorF(SceneModule,"[TextureCandidate] 提交结果不可判定，候选隔离 id={} status={} reason={}",
               static_cast<unsigned long long>(upload_id),
               ::hgl::render::vulkan::SubmitStatusName(submit_result.status),
               submit_result.reason?submit_result.reason:"");
    if(out_reason) *out_reason = upload->core.GetReason();
    return TextureCandidateSubmitOutcome::Quarantined;
}

TextureCandidateState TextureManager::PollTextureCandidateUpload(const uint64_t upload_id)
{
    TextureCandidateUpload *upload = FindCandidateUpload(upload_id);
    if(!upload)
        return TextureCandidateState::Empty;

    const TextureCandidateState state = upload->core.GetState();
    if(state != TextureCandidateState::Submitted)
        return state;

    const ::hgl::render::vulkan::SubmissionQueryResult query =
        upload->has_evidence ? upload->evidence.Query()
                             : ::hgl::render::vulkan::SubmissionQueryResult::Error;

    if(query == ::hgl::render::vulkan::SubmissionQueryResult::Complete)
    {
        if(!upload->core.IsCompletionReported())
        {
            if(!upload->cmd_buf || !upload->core.HasSubmissionToken())
            {
                MLogErrorF(SceneModule,"[TextureCandidate] 完成但缺少命令单元/凭据，隔离 id={}",
                           static_cast<unsigned long long>(upload_id));
                upload->core.ApplyCompletionQuery(::hgl::render::vulkan::SubmissionQueryResult::Error);
                upload->has_evidence = false;
                upload->evidence.Release();
                ClearProgramTexturePendingUpload(upload_id);
                return upload->core.GetState();
            }

            const ::hgl::render::vulkan::GpuSubmissionToken &token = upload->core.GetSubmissionToken();
            const ::hgl::render::vulkan::FrameDiag report = upload->cmd_buf->GetUseSet().ReportCompletion(
                token.queue_instance,token.submit_serial,
                ::hgl::render::vulkan::DependencyCompletion::Complete);

            if(!report.Ok() && report.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)
            {
                if(!upload->completion_report_logged)
                {
                    upload->completion_report_logged = true;
                    MLogErrorF(SceneModule,"[TextureCandidate] 完成回报被拒，保留在飞 id={} status={} reason={}",
                               static_cast<unsigned long long>(upload_id),
                               ::hgl::render::vulkan::FrameSubmitStatusName(report.status),
                               report.reason?report.reason:"");
                }
                return state;
            }

            upload->core.MarkCompletionReported();
        }

        upload->core.ApplyCompletionQuery(::hgl::render::vulkan::SubmissionQueryResult::Complete);
        upload->has_evidence = false;
        upload->evidence.Release();

        // 完成证明成立后：staging/CPU 快照/命令缓冲都可安全释放；候选图保留供发布。
        ReleaseCandidateUploadData(*upload,false,"candidate-complete");

        MLogInfoF(SceneModule,"[TextureCandidate] 候选上传完成 id={}",
                  static_cast<unsigned long long>(upload_id));

        if(upload->publish_hook)
        {
            const char *publish_reason = nullptr;
            const TextureCandidatePublishOutcome outcome = TryPublishCandidateUpload(*upload,&publish_reason);
            if(outcome != TextureCandidatePublishOutcome::Published)
                MLogWarningF(SceneModule,"[TextureCandidate] 自动发布未完成 id={} outcome={} reason={}",
                             static_cast<unsigned long long>(upload_id),
                             GetTextureCandidatePublishOutcomeName(outcome),
                             publish_reason?publish_reason:"");
        }

        return upload->core.GetState();
    }

    if(query == ::hgl::render::vulkan::SubmissionQueryResult::Pending)
    {
        upload->core.ApplyCompletionQuery(query);
        return upload->core.GetState();
    }

    MLogErrorF(SceneModule,"[TextureCandidate] 完成查询不可证明，候选隔离 id={} query={}",
               static_cast<unsigned long long>(upload_id),
               ::hgl::render::vulkan::SubmissionQueryResultName(query));
    upload->core.ApplyCompletionQuery(query);
    upload->has_evidence = false;
    upload->evidence.Release();
    ClearProgramTexturePendingUpload(upload_id);
    return upload->core.GetState();
}

int TextureManager::PollTextureCandidateUploads()
{
    int transitions = 0;

    for(int i = 0; i < candidate_uploads_.GetCount(); ++i)
    {
        TextureCandidateUpload *upload = candidate_uploads_[i];
        if(!upload)
            continue;

        const TextureCandidateState before = upload->core.GetState();
        if(before != TextureCandidateState::Submitted)
            continue;

        const TextureCandidateState after = PollTextureCandidateUpload(upload->id);
        if(after != before)
            ++transitions;
    }

    return transitions;
}

TextureCandidatePublishOutcome TextureManager::TryPublishCandidateUpload(TextureCandidateUpload &upload,const char **out_reason)
{
    auto fail = [out_reason](const TextureCandidatePublishOutcome outcome,const char *reason)
    {
        if(out_reason) *out_reason = reason;
        return outcome;
    };

    const TextureCandidateState state = upload.core.GetState();
    switch(state)
    {
        case TextureCandidateState::Published:
            return fail(TextureCandidatePublishOutcome::AlreadyPublished,"already-published");
        case TextureCandidateState::Prepared:
            return fail(TextureCandidatePublishOutcome::NotComplete,"not-submitted");
        case TextureCandidateState::Submitted:
            return fail(TextureCandidatePublishOutcome::NotComplete,"completion-not-proven");
        case TextureCandidateState::Discarded:
            return fail(TextureCandidatePublishOutcome::Rejected,"discarded");
        case TextureCandidateState::Quarantined:
            return fail(TextureCandidatePublishOutcome::Rejected,"quarantined");
        case TextureCandidateState::Empty:
            return fail(TextureCandidatePublishOutcome::Rejected,"empty");
        case TextureCandidateState::Complete:
            break;
    }

    auto discard_completed = [this,&upload](const char *reason)
    {
        const char *core_reason = nullptr;
        upload.core.MarkDiscarded(reason,&core_reason);
        ReleaseCandidateUploadData(upload,true,reason);
    };

    if(!upload.target || !texture_set.Contains(upload.target))
    {
        discard_completed("target-retired-before-publish");
        return fail(TextureCandidatePublishOutcome::TargetInvalid,"target-retired-before-publish");
    }

    if(upload.target->GetUniqueID() != upload.core.GetTargetUniqueID())
    {
        discard_completed("target-identity-changed");
        return fail(TextureCandidatePublishOutcome::TargetInvalid,"target-identity-changed");
    }

    TextureCandidateImageSpec current_spec;
    current_spec.width = upload.target->GetWidth();
    current_spec.height = upload.target->GetHeight();
    current_spec.layers = upload.target->GetLayer();
    current_spec.mip_levels = upload.target->GetMipLevel();
    current_spec.format = upload.target->GetFormat();

    if(current_spec != upload.core.GetSpec())
    {
        discard_completed("target-spec-changed");
        return fail(TextureCandidatePublishOutcome::TargetInvalid,"target-spec-changed");
    }

    if(upload.target->GetContentRevision() != upload.core.GetBaseContentRevision())
    {
        discard_completed("stale-base-revision");
        return fail(TextureCandidatePublishOutcome::StaleBase,"stale-base-revision");
    }

    const char *validate_reason = nullptr;
    if(!upload.core.ValidatePublish(upload.target->GetUniqueID(),
                                    upload.target->GetContentRevision(),
                                    current_spec,&validate_reason))
    {
        return fail(TextureCandidatePublishOutcome::Rejected,
                    validate_reason ? validate_reason : "publish-validation-failed");
    }

    if(!upload.publish_hook)
        return fail(TextureCandidatePublishOutcome::NoHook,"no-publish-hook");

    if(!upload.candidate)
        return fail(TextureCandidatePublishOutcome::Rejected,"candidate-missing");

    uint64_t next_revision = upload.target->GetContentRevision() + 1;
    if(next_revision == 0)
        next_revision = 1;

    if(!upload.publish_hook(upload.publish_user,upload.target,upload.candidate,next_revision,upload.core.GetReason()))
        return fail(TextureCandidatePublishOutcome::HookRejected,"publish-hook-rejected");

    // 钩子接受后在同一发布边界推进内容修订并落 Published 终态；失败/陈旧候选不递增修订。
    upload.target->MarkContentChanged();

    const char *publish_reason = nullptr;
    if(!upload.core.MarkPublished(&publish_reason))
        return fail(TextureCandidatePublishOutcome::Rejected,publish_reason?publish_reason:"mark-published-failed");

    MLogInfoF(SceneModule,"[TextureCandidate] 候选已发布 id={} target_uid={} revision={}",
              static_cast<unsigned long long>(upload.id),
              static_cast<unsigned long long>(upload.target->GetUniqueID()),
              static_cast<unsigned long long>(next_revision));

    if(out_reason) *out_reason = publish_reason ? publish_reason : "published";
    return TextureCandidatePublishOutcome::Published;
}

TextureCandidatePublishOutcome TextureManager::PublishTextureCandidateUpload(const uint64_t upload_id,const char **out_reason)
{
    TextureCandidateUpload *upload = FindCandidateUpload(upload_id);
    if(!upload)
    {
        if(out_reason) *out_reason = "unknown-upload-id";
        return TextureCandidatePublishOutcome::Rejected;
    }

    return TryPublishCandidateUpload(*upload,out_reason);
}

bool TextureManager::DiscardTextureCandidateUpload(const uint64_t upload_id,const char *reason)
{
    TextureCandidateUpload *upload = FindCandidateUpload(upload_id);
    if(!upload)
        return false;

    const TextureCandidateState state = upload->core.GetState();
    if(state != TextureCandidateState::Prepared && state != TextureCandidateState::Complete)
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 仅 Prepared/Complete 可主动丢弃 id={} state={}",
                   static_cast<unsigned long long>(upload_id),GetTextureCandidateStateName(state));
        return false;
    }

    const char *core_reason = nullptr;
    const char *why = (reason && *reason) ? reason : "discarded-by-owner";
    if(!upload->core.MarkDiscarded(why,&core_reason))
        return false;

    ReleaseCandidateUploadData(*upload,true,why);
    ClearProgramTexturePendingUpload(upload_id);
    return true;
}

bool TextureManager::FinalizeQuarantinedTextureCandidateUpload(const uint64_t upload_id,
                                                               const bool device_quiesce_proven,
                                                               const char *reason)
{
    TextureCandidateUpload *upload = FindCandidateUpload(upload_id);
    if(!upload)
        return false;

    const char *core_reason = nullptr;
    if(!upload->core.FinalizeQuarantined(device_quiesce_proven,&core_reason))
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 隔离候选不可收口 id={} proven={} reason={}",
                   static_cast<unsigned long long>(upload_id),device_quiesce_proven,
                   core_reason?core_reason:"");
        return false;
    }

    ReleaseCandidateUploadData(*upload,true,(reason && *reason) ? reason : "quarantine-finalized");
    ClearProgramTexturePendingUpload(upload_id);
    return true;
}

bool TextureManager::OnProgramTextureArrayPublish(void *user,
                                                  ::hgl::render::vulkan::Texture2DArray *target,
                                                  ::hgl::render::vulkan::Texture2DArray *candidate,
                                                  const uint64_t next_content_revision,
                                                  const char *reason)
{
    (void)reason;
    TextureManager *manager = static_cast<TextureManager *>(user);
    if(!manager || !target || !candidate)
        return false;

    TextureCandidateUpload *upload = nullptr;
    for(int i = 0; i < manager->candidate_uploads_.GetCount(); ++i)
    {
        TextureCandidateUpload *item = manager->candidate_uploads_[i];
        if(item && item->target == target && item->candidate == candidate
           && item->publish_hook == &TextureManager::OnProgramTextureArrayPublish)
        {
            upload = item;
            break;
        }
    }
    if(!upload)
        return false;
    if(!manager->CommitProgramTextureArrayPublish(target,candidate,upload->id,next_content_revision))
        return false;
    if(manager->candidate_upload_used_bytes_ >= upload->image_bytes)
        manager->candidate_upload_used_bytes_ -= upload->image_bytes;
    else
        manager->candidate_upload_used_bytes_ = 0;
    upload->image_bytes = 0;
    upload->candidate = nullptr;
    return true;
}

bool TextureManager::ReleaseTextureCandidateUpload(const uint64_t upload_id,const char *reason)
{
    int index = -1;
    for(int i = 0; i < candidate_uploads_.GetCount(); ++i)
    {
        if(candidate_uploads_[i] && candidate_uploads_[i]->id == upload_id)
        {
            index = i;
            break;
        }
    }

    if(index < 0)
        return false;

    TextureCandidateUpload *upload = candidate_uploads_[index];
    const TextureCandidateState state = upload->core.GetState();

    if(state != TextureCandidateState::Discarded && state != TextureCandidateState::Published)
    {
        MLogErrorF(SceneModule,"[TextureCandidate] 仅终态记录可释放 id={} state={}",
                   static_cast<unsigned long long>(upload_id),GetTextureCandidateStateName(state));
        return false;
    }

    ClearProgramTexturePendingUpload(upload_id);
    ReleaseCandidateUploadData(*upload,true,(reason && *reason) ? reason : "candidate-record-released");
    candidate_uploads_.Delete(index,1);
    delete upload;
    return true;
}

bool TextureManager::GetTextureCandidateUploadInfo(const uint64_t upload_id,TextureCandidateUploadInfo &out) const
{
    const TextureCandidateUpload *upload = FindCandidateUpload(upload_id);
    if(!upload)
        return false;

    out.id = upload->id;
    out.state = upload->core.GetState();
    out.spec = upload->core.GetSpec();
    out.target_unique_id = upload->core.GetTargetUniqueID();
    out.base_content_revision = upload->core.GetBaseContentRevision();
    out.total_snapshot_bytes = upload->core.GetTotalSnapshotBytes();
    out.accounted_bytes = upload->cpu_bytes + upload->staging_bytes + upload->image_bytes;
    out.has_submission_token = upload->core.HasSubmissionToken();
    out.submission_token = upload->core.GetSubmissionToken();
    out.completion_reported = upload->core.IsCompletionReported();
    out.reason = upload->core.GetReason();
    return true;
}

::hgl::render::vulkan::Texture2DArray *TextureManager::GetTextureCandidateImage(const uint64_t upload_id) const
{
    TextureCandidateUpload *upload = FindCandidateUpload(upload_id);
    return upload ? upload->candidate : nullptr;
}

uint32 TextureManager::CountTextureCandidateUploads() const
{
    return static_cast<uint32>(candidate_uploads_.GetCount());
}

uint32 TextureManager::CountQuarantinedTextureCandidateUploads() const
{
    uint32 count = 0;
    for(int i = 0; i < candidate_uploads_.GetCount(); ++i)
    {
        const TextureCandidateUpload *upload = candidate_uploads_[i];
        if(upload && upload->core.GetState() == TextureCandidateState::Quarantined)
            ++count;
    }
    return count;
}

}//namespace hgl::scene
