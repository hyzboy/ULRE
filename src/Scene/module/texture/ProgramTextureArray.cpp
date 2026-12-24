#include <hgl/scene/module/ProgramTextureArray.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/render/vulkan/VKBindlessTextureManager.h>
#include <hgl/render/vulkan/TextureRetireClock.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <cstring>

namespace hgl::scene
{
    uint32_t GetProgramTextureArrayPixelBytes(const VkFormat format) noexcept
    {
        switch(format)
        {
            case PF_R8UN: case PF_R8SN: case PF_R8US: case PF_R8SS:
            case PF_R8U: case PF_R8I: case PF_R8s:
                return 1u;
            case PF_RG8UN: case PF_RG8SN: case PF_RG8US: case PF_RG8SS:
            case PF_RG8U: case PF_RG8I: case PF_RG8s:
                return 2u;
            case PF_R16UN: case PF_R16SN: case PF_R16US: case PF_R16SS:
            case PF_R16U: case PF_R16I: case PF_R16F:
                return 2u;
            case PF_RG4UN: case PF_RGBA4: case PF_BGRA4: case PF_RGB565: case PF_BGR565:
            case PF_RGB5A1: case PF_BGR5A1: case PF_A1RGB5:
                return 2u;
            case PF_RG16UN: case PF_RG16SN: case PF_RG16US: case PF_RG16SS:
            case PF_RG16U: case PF_RG16I: case PF_RG16F:
                return 4u;
            case PF_RGBA8UN: case PF_RGBA8SN: case PF_RGBA8US: case PF_RGBA8SS:
            case PF_RGBA8U: case PF_RGBA8I: case PF_RGBA8s:
            case PF_BGRA8UN: case PF_BGRA8SN: case PF_BGRA8US: case PF_BGRA8SS:
            case PF_BGRA8U: case PF_BGRA8I: case PF_BGRA8s:
            case PF_ABGR8UN: case PF_ABGR8SN: case PF_ABGR8US: case PF_ABGR8SS:
            case PF_ABGR8U: case PF_ABGR8I: case PF_ABGR8s:
            case PF_A2RGB10UN: case PF_A2RGB10SN: case PF_A2RGB10US: case PF_A2RGB10SS:
            case PF_A2RGB10U: case PF_A2RGB10I: case PF_A2BGR10UN: case PF_A2BGR10SN:
            case PF_A2BGR10US: case PF_A2BGR10SS: case PF_A2BGR10U: case PF_A2BGR10I:
            case PF_R32U: case PF_R32I: case PF_R32F:
                return 4u;
            case PF_RGBA16UN: case PF_RGBA16SN: case PF_RGBA16US: case PF_RGBA16SS:
            case PF_RGBA16U: case PF_RGBA16I: case PF_RGBA16F:
            case PF_RG32U: case PF_RG32I: case PF_RG32F:
                return 8u;
            case PF_RGBA32U: case PF_RGBA32I: case PF_RGBA32F:
                return 16u;
            default:
                return 0u;
        }
    }

    bool ApplyProgramTextureArrayWrite(const TextureCandidateImageSpec &spec,
                                       const ValueArray<TextureCandidateSubresource> &subresources,
                                       uint8_t *pixels,
                                       const uint64_t pixel_bytes,
                                       const ProgramTextureArrayWrite &write,
                                       const char **out_reason)
    {
        const auto fail = [out_reason](const char *reason)
        {
            if(out_reason) *out_reason = reason;
            return false;
        };

        if(out_reason) *out_reason = "ok";
        if(!pixels || pixel_bytes == 0u || !write.data || write.size == 0u)
            return fail("invalid-write-argument");
        if(write.layer >= spec.layers || write.mip >= spec.mip_levels)
            return fail("layer-or-mip-out-of-range");

        const TextureCandidateSubresource *sub = nullptr;
        for(int i = 0; i < subresources.GetCount(); ++i)
        {
            const TextureCandidateSubresource &item = subresources[i];
            if(item.layer == write.layer && item.mip == write.mip)
            {
                sub = &item;
                break;
            }
        }
        if(!sub)
            return fail("subresource-missing");
        if(sub->offset > pixel_bytes || sub->size > pixel_bytes - sub->offset)
            return fail("subresource-bounds-invalid");

        const bool whole = write.width == 0u && write.height == 0u
                        && write.x == 0u && write.y == 0u && write.row_pitch == 0u;
        if(whole)
        {
            if(write.size != sub->size)
                return fail("whole-subresource-size-mismatch");
            memcpy(pixels + sub->offset, write.data, static_cast<size_t>(sub->size));
            return true;
        }

        const uint32_t bpp = GetProgramTextureArrayPixelBytes(spec.format);
        if(bpp == 0u)
            return fail("partial-write-format-unsupported");
        if(write.width == 0u || write.height == 0u)
            return fail("partial-write-extent-invalid");
        if(write.x >= sub->extent.width || write.y >= sub->extent.height
           || write.width > sub->extent.width - write.x
           || write.height > sub->extent.height - write.y)
            return fail("partial-write-rect-out-of-range");

        const uint64_t tight_row = static_cast<uint64_t>(write.width) * bpp;
        const uint64_t row_pitch = write.row_pitch == 0u ? tight_row : write.row_pitch;
        if(row_pitch < tight_row)
            return fail("partial-write-row-pitch-short");
        if(write.height > 1u && row_pitch > (UINT64_MAX - tight_row) / (write.height - 1u))
            return fail("partial-write-size-overflow");
        const uint64_t required = row_pitch * (write.height - 1u) + tight_row;
        if(write.size < required)
            return fail("partial-write-size-short");

        const uint8_t *src = static_cast<const uint8_t *>(write.data);
        for(uint32_t row = 0u; row < write.height; ++row)
        {
            const uint64_t dst_index = static_cast<uint64_t>(write.y + row) * sub->extent.width + write.x;
            const uint64_t dst_offset = sub->offset + dst_index * bpp;
            if(dst_offset > pixel_bytes || tight_row > pixel_bytes - dst_offset)
                return fail("partial-write-destination-overflow");
            memcpy(pixels + dst_offset, src + static_cast<uint64_t>(row) * row_pitch,
                   static_cast<size_t>(tight_row));
        }
        return true;
    }

    struct TextureManager::ProgramTextureArrayState
    {
        ::hgl::render::vulkan::Texture2DArray *target = nullptr;
        uint64_t target_unique_id = 0u;
        TextureCandidateImageSpec spec;
        ValueArray<TextureCandidateSubresource> subresources;
        ValueArray<uint8_t> pixels;
        uint64_t revision = 0u;
        uint64_t pending_upload_id = 0u;
        uint64_t pending_base_revision = 0u;
        ValueArray<uint8_t> pending_pixels;
    };

    TextureManager::ProgramTextureArrayState *TextureManager::FindProgramTextureArray(
        const ::hgl::render::vulkan::Texture2DArray *target) const
    {
        if(!target)
            return nullptr;
        for(int i = 0; i < program_texture_arrays_.GetCount(); ++i)
        {
            ProgramTextureArrayState *state = program_texture_arrays_[i];
            if(state && state->target == target && state->target_unique_id == target->GetUniqueID())
                return state;
        }
        return nullptr;
    }

    void TextureManager::ReleaseProgramTextureArrayState(ProgramTextureArrayState *state)
    {
        if(!state)
            return;
        const uint64_t current_bytes = static_cast<uint64_t>(state->pixels.GetCount());
        if(program_texture_authority_bytes_ >= current_bytes)
            program_texture_authority_bytes_ -= current_bytes;
        else
            program_texture_authority_bytes_ = 0u;
        for(int i = 0; i < program_texture_arrays_.GetCount(); ++i)
        {
            if(program_texture_arrays_[i] == state)
            {
                program_texture_arrays_.Delete(i,1);
                break;
            }
        }
        delete state;
    }

    void TextureManager::ClearProgramTexturePendingUpload(const uint64_t upload_id)
    {
        if(upload_id == 0u)
            return;
        for(int i = 0; i < program_texture_arrays_.GetCount(); ++i)
        {
            ProgramTextureArrayState *state = program_texture_arrays_[i];
            if(!state || state->pending_upload_id != upload_id)
                continue;
            state->pending_pixels.ClearAndDeallocate();
            state->pending_upload_id = 0u;
            state->pending_base_revision = 0u;
        }
    }

    void TextureManager::ReleaseProgramTextureArray(::hgl::render::vulkan::Texture2DArray *target)
    {
        ProgramTextureArrayState *state = FindProgramTextureArray(target);
        if(state)
            ReleaseProgramTextureArrayState(state);
    }

    bool TextureManager::RegisterProgramTextureArray(::hgl::render::vulkan::Texture2DArray *target,
                                                      const void *pixels,
                                                      const uint64_t bytes,
                                                      const char **out_reason)
    {
        const auto fail = [out_reason](const char *reason)
        {
            if(out_reason) *out_reason = reason;
            return false;
        };
        if(out_reason) *out_reason = "ok";
        if(!target || !pixels || bytes == 0u)
            return fail("invalid-register-argument");
        if(!texture_set.Contains(target))
            return fail("target-not-owned");
        if(FindProgramTextureArray(target))
            return fail("already-registered");

        ProgramTextureArrayState *state = new ProgramTextureArrayState();
        state->target = target;
        state->target_unique_id = target->GetUniqueID();
        state->spec.width = target->GetWidth();
        state->spec.height = target->GetHeight();
        state->spec.layers = target->GetLayer();
        state->spec.mip_levels = target->GetMipLevel();
        state->spec.format = target->GetFormat();
        uint64_t total_bytes = 0u;
        const char *plan_reason = nullptr;
        if(!BuildTextureCandidateSubresources(state->spec,state->subresources,total_bytes,&plan_reason)
           || total_bytes != bytes)
        {
            delete state;
            return fail(plan_reason ? plan_reason : "snapshot-bytes-mismatch");
        }
        if(!state->pixels.Resize(static_cast<int>(bytes)))
        {
            delete state;
            return fail("snapshot-allocation-failed");
        }
        memcpy(state->pixels.GetData(),pixels,static_cast<size_t>(bytes));
        state->revision = target->GetContentRevision();
        program_texture_authority_bytes_ += bytes;
        program_texture_arrays_.Add(state);
        return true;
    }

    bool TextureManager::GetProgramTextureArrayInfo(const ::hgl::render::vulkan::Texture2DArray *target,
                                                     ProgramTextureArrayInfo &out) const
    {
        out = ProgramTextureArrayInfo{};
        const ProgramTextureArrayState *state = FindProgramTextureArray(target);
        if(!state)
            return false;
        out.target_unique_id = state->target_unique_id;
        out.spec = state->spec;
        out.revision = state->revision;
        out.snapshot_bytes = static_cast<uint64_t>(state->pixels.GetCount());
        out.pending_upload_id = state->pending_upload_id;
        return true;
    }

    bool TextureManager::CopyProgramTextureArraySnapshot(const ::hgl::render::vulkan::Texture2DArray *target,
                                                          ValueArray<uint8_t> &out_pixels) const
    {
        out_pixels.Clear();
        const ProgramTextureArrayState *state = FindProgramTextureArray(target);
        if(!state || state->pixels.GetCount() == 0)
            return false;
        if(!out_pixels.Resize(state->pixels.GetCount()))
            return false;
        memcpy(out_pixels.GetData(),state->pixels.GetData(),
               static_cast<size_t>(state->pixels.GetCount()));
        return true;
    }

    uint64_t TextureManager::BeginProgramTextureArrayInitialUpload(::hgl::render::vulkan::Texture2DArray *target,
                                                                    const uint64_t expected_base_revision,
                                                                    const char **out_reason)
    {
        const auto fail = [out_reason](const char *reason) -> uint64_t
        {
            if(out_reason) *out_reason = reason;
            return 0u;
        };
        if(out_reason) *out_reason = "ok";
        if(!target)
            return fail("invalid-argument");
        ProgramTextureArrayState *state = FindProgramTextureArray(target);
        if(!state)
            return fail("target-not-registered");
        if(state->pending_upload_id != 0u)
            return fail("pending-update-exists");
        if(state->revision != expected_base_revision
           || target->GetContentRevision() != expected_base_revision)
            return fail("stale-base-revision");
        TextureCandidateImageSpec current_spec;
        current_spec.width = target->GetWidth();
        current_spec.height = target->GetHeight();
        current_spec.layers = target->GetLayer();
        current_spec.mip_levels = target->GetMipLevel();
        current_spec.format = target->GetFormat();
        if(current_spec != state->spec || target->GetUniqueID() != state->target_unique_id)
            return fail("target-changed");

        const uint64_t bytes = static_cast<uint64_t>(state->pixels.GetCount());
        if(bytes == 0u)
            return fail("empty-authority-snapshot");
        if(candidate_upload_budget_bytes_ != ~0ull)
        {
            const uint64_t estimate = bytes > (~0ull) / 3u ? ~0ull : bytes * 3u;
            const uint64_t baseline = candidate_upload_used_bytes_ + program_texture_authority_bytes_;
            if(estimate > candidate_upload_budget_bytes_
               || baseline > candidate_upload_budget_bytes_ - estimate)
                return fail("candidate-budget-exceeded");
        }

        const uint64_t upload_id = BeginTextureCandidateUpload(
            target,state->pixels.GetData(),bytes,expected_base_revision,
            &TextureManager::OnProgramTextureArrayPublish,this,"program-texture-array-initial");
        if(upload_id == 0u)
        {
            if(out_reason) *out_reason = "candidate-upload-rejected";
            return 0u;
        }
        state->pending_pixels.ClearAndDeallocate();
        state->pending_upload_id = upload_id;
        state->pending_base_revision = expected_base_revision;
        if(out_reason) *out_reason = "ok";
        return upload_id;
    }

    uint64_t TextureManager::BeginProgramTextureArrayUpdate(::hgl::render::vulkan::Texture2DArray *target,
                                                             const uint64_t expected_base_revision,
                                                             const ProgramTextureArrayWrite *writes,
                                                             const uint32_t write_count,
                                                             const char **out_reason)
    {
        const auto fail = [out_reason](const char *reason) -> uint64_t
        {
            if(out_reason) *out_reason = reason;
            return 0u;
        };
        if(out_reason) *out_reason = "ok";
        if(!target || !writes || write_count == 0u)
            return fail("invalid-update-argument");

        ProgramTextureArrayState *state = FindProgramTextureArray(target);
        if(!state)
            return fail("target-not-registered");
        if(state->pending_upload_id != 0u)
            return fail("pending-update-exists");

        TextureCandidateImageSpec current_spec;
        current_spec.width = target->GetWidth();
        current_spec.height = target->GetHeight();
        current_spec.layers = target->GetLayer();
        current_spec.mip_levels = target->GetMipLevel();
        current_spec.format = target->GetFormat();
        if(current_spec != state->spec || target->GetUniqueID() != state->target_unique_id)
            return fail("target-changed");
        if(expected_base_revision != state->revision
           || target->GetContentRevision() != expected_base_revision)
            return fail("stale-base-revision");

        ValueArray<uint8_t> candidate_pixels;
        if(!candidate_pixels.Resize(state->pixels.GetCount()))
            return fail("candidate-snapshot-allocation-failed");
        memcpy(candidate_pixels.GetData(),state->pixels.GetData(),
               static_cast<size_t>(state->pixels.GetCount()));
        const uint64_t pixel_bytes = static_cast<uint64_t>(candidate_pixels.GetCount());

        for(uint32_t i = 0u; i < write_count; ++i)
        {
            const char *write_reason = nullptr;
            if(!ApplyProgramTextureArrayWrite(state->spec,state->subresources,
                                              candidate_pixels.GetData(),pixel_bytes,
                                              writes[i],&write_reason))
            {
                candidate_pixels.ClearAndDeallocate();
                return fail(write_reason ? write_reason : "write-rejected");
            }
        }

        const uint64_t pending_bytes = pixel_bytes;
        if(candidate_upload_budget_bytes_ != ~0ull)
        {
            const uint64_t estimate = pending_bytes > (~0ull) / 3u ? ~0ull : pending_bytes * 3u;
            const uint64_t baseline = candidate_upload_used_bytes_ + program_texture_authority_bytes_;
            if(estimate > candidate_upload_budget_bytes_
               || pending_bytes > candidate_upload_budget_bytes_ - estimate
               || baseline > candidate_upload_budget_bytes_ - estimate - pending_bytes)
            {
                candidate_pixels.ClearAndDeallocate();
                return fail("candidate-budget-exceeded");
            }
        }

        const uint64_t upload_id = BeginTextureCandidateUpload(
            target,candidate_pixels.GetData(),pixel_bytes,expected_base_revision,
            &TextureManager::OnProgramTextureArrayPublish,this,"program-texture-array");
        if(upload_id == 0u)
        {
            if(out_reason) *out_reason = "candidate-upload-rejected";
            candidate_pixels.ClearAndDeallocate();
            return 0u;
        }

        state->pending_pixels = candidate_pixels;
        state->pending_upload_id = upload_id;
        state->pending_base_revision = expected_base_revision;
        if(out_reason) *out_reason = "ok";
        return upload_id;
    }

    bool TextureManager::CommitProgramTextureArrayPublish(::hgl::render::vulkan::Texture2DArray *target,
                                                           ::hgl::render::vulkan::Texture2DArray *candidate,
                                                           const uint64_t upload_id,
                                                           const uint64_t next_content_revision)
    {
        if(!target || !candidate || upload_id == 0u)
            return false;

        ProgramTextureArrayState *state = FindProgramTextureArray(target);
        if(!state || state->pending_upload_id != upload_id
           || state->target_unique_id != target->GetUniqueID()
           || state->revision != state->pending_base_revision
           || target->GetContentRevision() != state->revision
           || (state->pending_pixels.GetCount() != 0
               && state->pending_pixels.GetCount() != state->pixels.GetCount())
           || state->pixels.GetCount() == 0)
            return false;

        ::hgl::render::vulkan::BindlessTextureManager *bindless = nullptr;
        bool had_bindless_handle = false;
        if(GraphicsContext *gc = GetGraphicsContext())
        {
            bindless = gc->GetBindlessTextureManager();
            had_bindless_handle = bindless
                && bindless->GetTextureHandle(target->GetUniqueID()) != 0u;
        }

        const uint64_t retire_serial = GetRetireSubmitSerial();
        target->SwapDataWith(*candidate);
        if(had_bindless_handle
           && !bindless->RefreshRegisteredTexture(target,retire_serial))
        {
            target->SwapDataWith(*candidate);
            MLogErrorF(SceneModule,"[ProgramTextureArray] bindless 刷新失败，保留旧图 target_uid={}",
                       static_cast<unsigned long long>(target->GetUniqueID()));
            return false;
        }

        // 旧图现由 candidate 对象持有，随待删队列在完成证据成立后销毁。
        const uint64_t ready_epoch =
            ::hgl::render::vulkan::TextureRetireEpochFromSubmit(retire_serial);
        PendingTextureDelete pending{};
        pending.texture = candidate;
        pending.ready_epoch = ready_epoch;
        pending_texture_deletes_.Add(pending);

        if(state->pending_pixels.GetCount() != 0)
        {
            state->pixels = state->pending_pixels;
            state->pending_pixels.ClearAndDeallocate();
        }
        state->pending_upload_id = 0u;
        state->pending_base_revision = 0u;
        state->revision = next_content_revision;
        return true;
    }
}
