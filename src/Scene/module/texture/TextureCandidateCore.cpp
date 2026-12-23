#include<hgl/scene/module/TextureCandidateUpload.h>
#include<hgl/render/vulkan/Format.h>
namespace hgl::scene
{
namespace
{
    constexpr uint64_t kMaxManagedSnapshotBytes = 0x7fffffffull;

    bool ComputeLevelBytes(const VkFormat format,const uint32_t width,const uint32_t height,
                           uint64_t &out_bytes,const char **out_reason)
    {
        out_bytes = 0;

        if(width == 0 || height == 0)
        {
            if(out_reason) *out_reason = "zero-extent";
            return false;
        }

        if(::hgl::render::vulkan::IsBlockCompressedFormat(format))
        {
            uint32_t bytes = 0;
            if(!::hgl::render::vulkan::GetBlockCompressedLevelBytes(format,width,height,bytes) || bytes == 0)
            {
                if(out_reason) *out_reason = "unsupported-block-format-level";
                return false;
            }
            out_bytes = bytes;
            return true;
        }

        const uint32_t stride = ::hgl::render::vulkan::GetStrideByFormat(format);
        if(stride == 0)
        {
            if(out_reason) *out_reason = "unsupported-format-stride";
            return false;
        }

        const uint64_t row_bytes = static_cast<uint64_t>(stride) * width;
        if(row_bytes == 0 || row_bytes > (~0ull) / height)
        {
            if(out_reason) *out_reason = "level-size-overflow";
            return false;
        }

        out_bytes = row_bytes * height;
        return true;
    }

    uint32_t MaxMipLevelsFor(const uint32_t width,const uint32_t height)
    {
        uint32_t max_dim = width > height ? width : height;
        uint32_t levels = 0;
        while(max_dim > 0)
        {
            ++levels;
            max_dim >>= 1;
        }
        return levels;
    }
}//namespace

bool BuildTextureCandidateSubresources(const TextureCandidateImageSpec &spec,
                                       ValueArray<TextureCandidateSubresource> &out_subresources,
                                       uint64_t &out_total_bytes,
                                       const char **out_reason)
{
    out_subresources.Clear();
    out_total_bytes = 0;

    if(spec.width == 0 || spec.height == 0 || spec.layers == 0 || spec.mip_levels == 0)
    {
        if(out_reason) *out_reason = "invalid-spec-dimension";
        return false;
    }

    if(!::hgl::render::vulkan::CheckVulkanFormat(spec.format))
    {
        if(out_reason) *out_reason = "unknown-format";
        return false;
    }

    if(spec.mip_levels > MaxMipLevelsFor(spec.width,spec.height))
    {
        if(out_reason) *out_reason = "too-many-mip-levels";
        return false;
    }

    const uint64_t cell_count = static_cast<uint64_t>(spec.layers) * spec.mip_levels;
    if(cell_count == 0 || cell_count > kMaxManagedSnapshotBytes)
    {
        if(out_reason) *out_reason = "too-many-subresources";
        return false;
    }

    if(!out_subresources.Reserve(static_cast<int>(cell_count)))
    {
        if(out_reason) *out_reason = "subresource-reserve-failed";
        return false;
    }

    uint64_t offset = 0;
    for(uint32_t layer = 0; layer < spec.layers; ++layer)
    {
        for(uint32_t mip = 0; mip < spec.mip_levels; ++mip)
        {
            const uint32_t width  = spec.width  >> mip;
            const uint32_t height = spec.height >> mip;
            const uint32_t w = width  ? width  : 1u;
            const uint32_t h = height ? height : 1u;

            uint64_t level_bytes = 0;
            if(!ComputeLevelBytes(spec.format,w,h,level_bytes,out_reason))
                return false;

            if(offset > (~0ull) - level_bytes)
            {
                if(out_reason) *out_reason = "snapshot-size-overflow";
                out_subresources.Clear();
                out_total_bytes = 0;
                return false;
            }

            TextureCandidateSubresource sub;
            sub.mip    = mip;
            sub.layer  = layer;
            sub.extent = VkExtent2D{w,h};
            sub.offset = offset;
            sub.size   = level_bytes;

            out_subresources.Add(sub);
            offset += level_bytes;
        }
    }

    out_total_bytes = offset;
    if(out_total_bytes == 0 || out_total_bytes > kMaxManagedSnapshotBytes)
    {
        if(out_reason) *out_reason = "snapshot-size-limit";
        out_subresources.Clear();
        out_total_bytes = 0;
        return false;
    }

    return true;
}

bool TextureCandidateLayout::Init(const uint32_t mip_levels,const uint32_t layers,const VkImageLayout initial)
{
    Reset();

    if(mip_levels == 0 || layers == 0)
        return false;

    const uint64_t cell_count = static_cast<uint64_t>(mip_levels) * layers;
    if(cell_count == 0 || cell_count > kMaxManagedSnapshotBytes)
        return false;

    mip_levels_ = mip_levels;
    layers_     = layers;
    if(!layouts_.Resize(static_cast<int>(cell_count)))
    {
        Reset();
        return false;
    }

    for(int i = 0; i < layouts_.GetCount(); ++i)
        layouts_[i] = initial;

    return true;
}

void TextureCandidateLayout::Reset()
{
    mip_levels_ = 0;
    layers_ = 0;
    layouts_.ClearAndDeallocate();
}

VkImageLayout TextureCandidateLayout::Get(const uint32_t mip,const uint32_t layer) const
{
    if(!IsInitialized() || mip >= mip_levels_ || layer >= layers_)
        return VK_IMAGE_LAYOUT_UNDEFINED;

    return layouts_[static_cast<int>(mip * layers_ + layer)];
}

bool TextureCandidateLayout::Set(const uint32_t mip,const uint32_t layer,const VkImageLayout layout)
{
    if(!IsInitialized() || mip >= mip_levels_ || layer >= layers_)
        return false;

    layouts_[static_cast<int>(mip * layers_ + layer)] = layout;
    return true;
}

bool TextureCandidateLayout::AllInLayout(const VkImageLayout layout) const
{
    if(!IsInitialized() || layouts_.GetCount() == 0 || !layouts_.GetData())
        return false;

    for(int i = 0; i < layouts_.GetCount(); ++i)
        if(layouts_[i] != layout)
            return false;

    return true;
}

bool TextureCandidateTransactionCore::Prepare(const TextureCandidateImageSpec &spec,
                                              const uint64_t target_unique_id,
                                              const uint64_t base_content_revision,
                                              const uint64_t snapshot_bytes,
                                              const char **out_reason)
{
    if(out_reason) *out_reason = "empty";

    if(state_ != TextureCandidateState::Empty)
    {
        if(out_reason) *out_reason = "already-prepared";
        return false;
    }

    if(target_unique_id == 0)
    {
        if(out_reason) *out_reason = "invalid-target-identity";
        return false;
    }

    ValueArray<TextureCandidateSubresource> subresources;
    uint64_t total_bytes = 0;
    const char *reason = nullptr;
    if(!BuildTextureCandidateSubresources(spec,subresources,total_bytes,&reason))
    {
        if(out_reason) *out_reason = reason ? reason : "subresource-plan-failed";
        return false;
    }

    if(snapshot_bytes == 0 || total_bytes != snapshot_bytes)
    {
        if(out_reason) *out_reason = "snapshot-size-mismatch";
        return false;
    }

    if(!layout_.Init(spec.mip_levels,spec.layers,VK_IMAGE_LAYOUT_UNDEFINED))
    {
        if(out_reason) *out_reason = "layout-table-init-failed";
        return false;
    }

    spec_ = spec;
    target_unique_id_ = target_unique_id;
    base_content_revision_ = base_content_revision;
    total_snapshot_bytes_ = total_bytes;
    subresources_ = subresources;
    submission_token_.Reset();
    last_query_ = ::hgl::render::vulkan::SubmissionQueryResult::Pending;
    completion_reported_ = false;
    state_ = TextureCandidateState::Prepared;
    reason_ = "prepared";

    if(out_reason) *out_reason = reason_;
    return true;
}

bool TextureCandidateTransactionCore::BindSubmitResult(const ::hgl::render::vulkan::SubmitResult &result)
{
    if(state_ != TextureCandidateState::Prepared)
        return false;

    reason_ = result.reason ? result.reason : "submit";

    if(result.IsSubmitted())
    {
        submission_token_ = result.token;
        last_query_ = ::hgl::render::vulkan::SubmissionQueryResult::Pending;
        completion_reported_ = false;

        for(int i = 0; i < subresources_.GetCount(); ++i)
        {
            const TextureCandidateSubresource &sub = subresources_[i];
            if(!layout_.Set(sub.mip,sub.layer,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL))
            {
                submission_token_.Reset();
                layout_.Reset();
                state_ = TextureCandidateState::Quarantined;
                reason_ = "candidate-layout-record-failed";
                return true;
            }
        }

        state_ = TextureCandidateState::Submitted;
        return true;
    }

    if(result.IsDeterministicNotSubmitted())
    {
        submission_token_.Reset();
        layout_.Reset();
        state_ = TextureCandidateState::Discarded;
        return true;
    }

    // Failed / Unknown：驱动调用可能已经发出。不得回滚成「未提交」，
    // 候选资源必须保留并隔离，等待设备静默证明或外部收口。
    submission_token_.Reset();
    state_ = TextureCandidateState::Quarantined;
    return true;
}

bool TextureCandidateTransactionCore::ApplyCompletionQuery(const ::hgl::render::vulkan::SubmissionQueryResult query)
{
    if(state_ != TextureCandidateState::Submitted)
        return false;

    last_query_ = query;

    switch(query)
    {
        case ::hgl::render::vulkan::SubmissionQueryResult::Complete:
            state_ = TextureCandidateState::Complete;
            reason_ = "complete";
            return true;

        case ::hgl::render::vulkan::SubmissionQueryResult::Pending:
            reason_ = "completion-pending";
            return false;

        case ::hgl::render::vulkan::SubmissionQueryResult::Invalid:
        case ::hgl::render::vulkan::SubmissionQueryResult::DeviceLost:
        case ::hgl::render::vulkan::SubmissionQueryResult::Error:
        default:
            state_ = TextureCandidateState::Quarantined;
            reason_ = ::hgl::render::vulkan::SubmissionQueryResultName(query);
            return false;
    }
}

bool TextureCandidateTransactionCore::ValidatePublish(const uint64_t current_unique_id,
                                                      const uint64_t current_content_revision,
                                                      const TextureCandidateImageSpec &current_spec,
                                                      const char **out_reason) const
{
    auto fail = [out_reason](const char *reason)
    {
        if(out_reason) *out_reason = reason;
        return false;
    };

    switch(state_)
    {
        case TextureCandidateState::Empty:       return fail("empty");
        case TextureCandidateState::Prepared:    return fail("not-submitted");
        case TextureCandidateState::Submitted:   return fail("completion-not-proven");
        case TextureCandidateState::Published:   return fail("already-published");
        case TextureCandidateState::Discarded:   return fail("discarded");
        case TextureCandidateState::Quarantined: return fail("quarantined");
        case TextureCandidateState::Complete:    break;
    }

    if(!completion_reported_)
        return fail("completion-not-reported");

    if(last_query_ != ::hgl::render::vulkan::SubmissionQueryResult::Complete)
        return fail("completion-not-proven");

    if(!submission_token_.IsValid())
        return fail("missing-submission-token");

    if(current_unique_id == 0 || current_unique_id != target_unique_id_)
        return fail("target-identity-changed");

    if(current_content_revision != base_content_revision_)
        return fail("stale-base-revision");

    if(current_spec != spec_)
        return fail("target-spec-changed");

    if(layout_.GetMipLevels() != spec_.mip_levels || layout_.GetLayers() != spec_.layers)
        return fail("candidate-layout-mismatch");

    if(!layout_.AllShaderReadable())
        return fail("candidate-layout-not-readable");

    if(out_reason) *out_reason = "publish-validated";
    return true;
}

bool TextureCandidateTransactionCore::MarkPublished(const char **out_reason)
{
    if(state_ != TextureCandidateState::Complete || !completion_reported_ || !submission_token_.IsValid())
    {
        if(out_reason) *out_reason = "not-complete";
        return false;
    }

    state_ = TextureCandidateState::Published;
    reason_ = "published";
    if(out_reason) *out_reason = reason_;
    return true;
}

bool TextureCandidateTransactionCore::MarkDiscarded(const char *reason,const char **out_reason)
{
    const char *why = (reason && *reason) ? reason : "discarded";

    if(state_ == TextureCandidateState::Discarded)
    {
        if(out_reason) *out_reason = reason_;
        return true;
    }

    if(state_ != TextureCandidateState::Prepared && state_ != TextureCandidateState::Complete)
    {
        if(out_reason) *out_reason = "state-not-discardable";
        return false;
    }

    submission_token_.Reset();
    layout_.Reset();
    completion_reported_ = false;
    state_ = TextureCandidateState::Discarded;
    reason_ = why;
    if(out_reason) *out_reason = reason_;
    return true;
}

bool TextureCandidateTransactionCore::FinalizeQuarantined(const bool device_quiesce_proven,const char **out_reason)
{
    if(state_ != TextureCandidateState::Quarantined)
    {
        if(out_reason) *out_reason = "not-quarantined";
        return false;
    }

    if(!device_quiesce_proven)
    {
        if(out_reason) *out_reason = "device-quiesce-not-proven";
        return false;
    }

    submission_token_.Reset();
    layout_.Reset();
    completion_reported_ = false;
    state_ = TextureCandidateState::Discarded;
    reason_ = "quarantined-finalized";
    if(out_reason) *out_reason = reason_;
    return true;
}
}//namespace hgl::scene
