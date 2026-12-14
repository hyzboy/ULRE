#include <hgl/ecs/support/cull/ClusterLodSelection.h>
#include <hgl/ecs/support/cull/CullComputeUse.h>
#include <hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include <hgl/ecs/support/render/FramePassScheduler.h>
#include <hgl/scene/core/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/mtl/ShaderLibraryPack.h>
#include <hgl/vk/CommandBuffer.h>
#include <hgl/vk/Device.h>
#include <hgl/vk/VKBufferReadback.h>
#include <hgl/vk/buffer/Buffer.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/vk/pipeline/VKComputePipeline.h>
#include <hgl/log/Log.h>

namespace hgl::ecs
{
    bool ClusterLodSelection::Init(scene::GraphicsContext *graphics)
    {
        if (graphics_ || !graphics)
        {
            GLogError(u8"[ClusterLOD] Initialization requires an empty selection and graphics context");
            return false;
        }
        graphics_ = graphics;
        buffers_ = graphics->GetBufferManager();
        auto *manager = graphics->GetMaterialManager();
        if (!buffers_ || !manager)
            return false;

        auto create_pipeline = [manager](const char *name, const OSString &path)
        {
#if ULRE_ENABLE_SHADER_PROGRAM_BUILD
            AnsiString source;
            if (!mtl::ReadShaderLibraryText(path, source))
            {
                GLogError(u8"[ClusterLOD] Shader source unavailable: %s", name);
                return static_cast<vk::ComputePipeline *>(nullptr);
            }
            return manager->CreateComputePipeline(AnsiString(name), source, sizeof(ClusterLodPush));
#else
            return manager->CreateComputePipelineFromCache(AnsiString(name), sizeof(ClusterLodPush));
#endif
        };
        select_ = create_pipeline("ClusterLOD.Select", OS_TEXT("module/cluster/cluster_lod_select.comp"));
        finalize_ = create_pipeline("ClusterLOD.Finalize", OS_TEXT("module/cluster/cluster_lod_finalize.comp"));
        if (!select_ || !finalize_)
        {
            GLogError(u8"[ClusterLOD] Compute pipeline creation failed");
            return false;
        }
        select_handle_ = manager->HandleOfComputePipeline(select_);
        finalize_handle_ = manager->HandleOfComputePipeline(finalize_);
        for (uint32_t phase = 0; phase < 2; ++phase)
        {
            const char *name = phase ? "ClusterLOD.Late" : "ClusterLOD.Early";
            scratch_[phase] = graphics->GetDevice()->CreateBuffer(
                name,
                VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT
                    | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT
                    | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                kSlotBytes * HGL_FRAME_SLOT_TOTAL, kSlotBytes * HGL_FRAME_SLOT_TOTAL, nullptr,
                vk::BufferAllocPolicy::Auto, vk::SharingMode::Exclusive);
            if (!scratch_[phase])
                return false;
            scratch_handle_[phase] = buffers_->RegisterDeviceBuffer(scratch_[phase]);
            if (!scratch_handle_[phase].IsValid())
            {
                vk::BufferLifecycleAccess::Destroy(scratch_[phase]);
                scratch_[phase] = nullptr;
                GLogError(u8"[ClusterLOD] Scratch registration failed");
                return false;
            }
            address_[phase] =
                buffers_->GetDeviceBufferAddressAligned16(scratch_handle_[phase]).Resolve();

            ClusterLodStats initial[HGL_FRAME_SLOT_TOTAL]{};
            stats_[phase] = graphics->GetDevice()->CreateBuffer(
                phase ? "ClusterLOD.LateStats" : "ClusterLOD.EarlyStats",
                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                sizeof(initial), sizeof(initial), initial,
                vk::BufferAllocPolicy::Readback, vk::SharingMode::Exclusive);
            if (!stats_[phase])
                return false;
            stats_handle_[phase] = buffers_->RegisterDeviceBuffer(stats_[phase]);
            if (!stats_handle_[phase].IsValid())
            {
                vk::BufferLifecycleAccess::Destroy(stats_[phase]);
                stats_[phase] = nullptr;
                GLogError(u8"[ClusterLOD] Stats registration failed");
                return false;
            }
            if (!address_[phase])
                return false;
        }
        return true;
    }

    bool ClusterLodSelection::Shutdown()
    {
        bool retired = true;
        for (uint32_t phase = 0; phase < 2; ++phase)
        {
            auto release = [this, &retired](vk::Buffer *&buffer, BufferHandle &handle)
            {
                if (!buffer && !handle.IsValid())
                    return;
                if (!buffers_ || !buffer || !handle.IsValid()
                    || buffers_->ReleaseByHandle(
                        buffer->GetHandle(), buffer->GetBufferKind(), "cluster-lod")
                            == scene::BufferReleaseStatus::Failed)
                {
                    GLogError(u8"[ClusterLOD] Retirement rejected; identity retained");
                    retired = false;
                    return;
                }
                buffer = nullptr;
                handle = BufferHandle();
            };
            release(scratch_[phase], scratch_handle_[phase]);
            release(stats_[phase], stats_handle_[phase]);
            if (!scratch_[phase])
                address_[phase] = 0;
        }
        if (retired)
        {
            select_ = finalize_ = nullptr;
            select_handle_ = finalize_handle_ = PipelineHandle();
            graphics_ = nullptr;
            buffers_ = nullptr;
            for (auto &phase : recorded_)
                for (bool &slot : phase)
                    slot = false;
        }
        return retired;
    }

    uint64_t ClusterLodSelection::Address(const uint32_t slot, const bool late) const
    {
        return slot < HGL_FRAME_SLOT_TOTAL && address_[late]
            ? address_[late] + VkDeviceSize(slot) * kSlotBytes : 0;
    }

    bool ClusterLodSelection::ReadStats(const uint32_t slot, const bool late,
                                       ClusterLodStats &result) const
    {
        if (slot >= HGL_FRAME_SLOT_TOTAL || !stats_[late])
            return false;
        auto *gpu = stats_[late]->GetGPUBuffer();
        const void *mapped = gpu->Map(VkDeviceSize(slot) * sizeof(result), sizeof(result));
        if (!mapped)
            return false;
        auto *memory = stats_[late]->GetMemory();
        const bool valid = memory && memory->InvalidateMapped();
        if (valid)
            result = *static_cast<const ClusterLodStats *>(mapped);
        gpu->Unmap();
        return valid;
    }

    bool ClusterLodSelection::Prepare(vk::CommandBuffer *cmd, const uint32_t slot, const bool late)
    {
        if (!cmd || !Address(slot, late))
            return false;
        // The frame owner has already waited for this frame slot, just as for its CPU arena.
        // Only 64 bytes of host-visible diagnostics are read; no queue submit or wait is added.
        if (recorded_[late][slot])
        {
            ClusterLodStats previous;
            if (!ReadStats(slot, late, previous))
            {
                GLogError(u8"[ClusterLOD] Completed-slot diagnostics unavailable");
                return false;
            }
            if (previous.overflow || previous.invalid)
            {
                GLogError(u8"[ClusterLOD] Selection rejected: slot=%u late=%u overflow=%u invalid=%u words=%u/%u",
                          slot, late, previous.overflow, previous.invalid,
                          previous.allocated_words, kDataWords);
                return false;
            }
        }
        const vk::FrameDiag use =
            RecordComputeUse(cmd, buffers_, scratch_handle_[late], vk::ResourceUsage::Write);
        const vk::FrameDiag stats_use =
            RecordComputeUse(cmd, buffers_, stats_handle_[late], vk::ResourceUsage::Write);
        if ((use.status != vk::FrameSubmitStatus::Ok && use.status != vk::FrameSubmitStatus::Already)
            || (stats_use.status != vk::FrameSubmitStatus::Ok
                && stats_use.status != vk::FrameSubmitStatus::Already))
        {
            GLogError(u8"[ClusterLOD] Resource use rejected: %s / %s", use.reason, stats_use.reason);
            return false;
        }
        const VkBuffer buffer = buffers_->GetDeviceVkBuffer(scratch_handle_[late]);
        const VkDeviceSize offset = VkDeviceSize(slot) * kSlotBytes;
        cmd->FillBuffer(buffer, offset, sizeof(ClusterLodStats), 0);
        cmd->BufferMemoryBarrier2(buffer,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            offset, sizeof(ClusterLodStats));
        cmd->FillBuffer(buffer, offset + 4, 8, 1);
        cmd->FillBuffer(buffer, offset + 44, 4, kItemCapacity);
        cmd->FillBuffer(buffer, offset + 48, 4, kDataWords);
        cmd->BufferMemoryBarrier2(buffer,
            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
            offset, sizeof(ClusterLodStats));
        return true;
    }

    bool ClusterLodSelection::ReadSelection(const uint32_t slot, const bool late,
                                           ValueArray<uint32_t> &words) const
    {
        return slot < HGL_FRAME_SLOT_TOTAL && scratch_[late]
            && words.Resize(static_cast<int>(kSlotBytes / sizeof(uint32_t)))
            && vk::ReadbackBuffer(scratch_[late], VkDeviceSize(slot) * kSlotBytes,
                                   kSlotBytes, words.GetData());
    }

    bool ClusterLodSelection::Record(vk::CommandBuffer *cmd, const ClusterLodPush &push)
    {
        if (!cmd || !select_ || !finalize_ || !push.scratch || !push.l2w_indices)
            return false;
        const bool late = push.instance_offset != 0;
        const uint64_t offset = push.scratch - address_[late];
        if (offset >= kSlotBytes * HGL_FRAME_SLOT_TOTAL || offset % kSlotBytes != 0)
        {
            GLogError(u8"[ClusterLOD] Invalid phase/slot scratch address");
            return false;
        }
        const uint32_t slot = static_cast<uint32_t>(offset / kSlotBytes);
        if (!detail::RecordPipelineReadUse(cmd, select_handle_, "cluster-lod-select")
            || !detail::RecordPipelineReadUse(cmd, finalize_handle_, "cluster-lod-finalize"))
            return false;
        cmd->MemoryBarrier2(
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
            VK_ACCESS_2_SHADER_WRITE_BIT,
            VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        if (!cmd->BindPipeline(select_))
            return false;
        vkCmdPushConstants(*cmd, select_->GetPipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
        cmd->DispatchIndirect(buffers_->GetDeviceVkBuffer(scratch_handle_[late]), offset);
        cmd->MemoryBarrier2(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                           VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT);
        if (push.batch_count)
        {
            if (!cmd->BindPipeline(finalize_))
                return false;
            vkCmdPushConstants(*cmd, finalize_->GetPipelineLayout(), VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            cmd->Dispatch((push.batch_count + 63u) / 64u, 1, 1);
        }
        cmd->MemoryBarrier2(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                           VK_ACCESS_2_SHADER_WRITE_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferCopy copy{offset, VkDeviceSize(slot) * sizeof(ClusterLodStats), sizeof(ClusterLodStats)};
        vkCmdCopyBuffer(*cmd, buffers_->GetDeviceVkBuffer(scratch_handle_[late]),
                        buffers_->GetDeviceVkBuffer(stats_handle_[late]), 1, &copy);
        cmd->MemoryBarrier2(VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_PIPELINE_STAGE_2_HOST_BIT,
                           VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_ACCESS_2_HOST_READ_BIT);
        recorded_[late][slot] = true;
        return true;
    }

    bool ClusterLodSelection::Declare(FramePassScheduler &scheduler, const uint32_t slot, const bool late)
    {
        constexpr auto stages = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                              | VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        constexpr auto access = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT
                              | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT
                              | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        return slot < HGL_FRAME_SLOT_TOTAL && scratch_[late] && stats_[late]
            && scheduler.DeclareShadowBuffer(scratch_[late], VkDeviceSize(slot) * kSlotBytes,
                                             kSlotBytes, stages, access, true)
            && scheduler.DeclareShadowBuffer(stats_[late], VkDeviceSize(slot) * sizeof(ClusterLodStats),
                sizeof(ClusterLodStats), VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true);
    }
}
