#include <hgl/ecs/support/cull/ClusterLodSelection.h>
#include <hgl/ecs/support/cull/CullComputeUse.h>
#include <hgl/ecs/support/lifecycle/PipelineUseGate.h>
#include <hgl/ecs/support/render/FramePassScheduler.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/VKBufferReadback.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/render/vulkan/pipeline/VKComputePipeline.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs
{
    bool ClusterLodSelection::Init(scene::GraphicsContext *graphics)
    {
        if (graphics_ || !graphics)
        {
            MLogErrorF(ECSCull,"[ClusterLOD] Initialization requires an empty selection and graphics context");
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
            if (!scene::assets::ReadShaderLibraryText(path, source))
            {
                MLogErrorF(ECSCull,"[ClusterLOD] Shader source unavailable: {}", name);
                return static_cast<::hgl::render::vulkan::ComputePipeline *>(nullptr);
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
            MLogErrorF(ECSCull,"[ClusterLOD] Compute pipeline creation failed");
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
                kSlotBytes * 1u, kSlotBytes * 1u, nullptr,
                ::hgl::render::vulkan::BufferAllocPolicy::Auto, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!scratch_[phase])
                return false;
            scratch_handle_[phase] = buffers_->RegisterDeviceBuffer(scratch_[phase]);
            if (!scratch_handle_[phase].IsValid())
            {
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(scratch_[phase]);
                scratch_[phase] = nullptr;
                MLogErrorF(ECSCull,"[ClusterLOD] Scratch registration failed");
                return false;
            }
            address_[phase] =
                buffers_->GetDeviceBufferAddressAligned16(scratch_handle_[phase]).Resolve();

            ClusterLodStats initial[1u]{};
            stats_[phase] = graphics->GetDevice()->CreateBuffer(
                phase ? "ClusterLOD.LateStats" : "ClusterLOD.EarlyStats",
                VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                sizeof(initial), sizeof(initial), initial,
                ::hgl::render::vulkan::BufferAllocPolicy::Readback, ::hgl::render::vulkan::SharingMode::Exclusive);
            if (!stats_[phase])
                return false;
            stats_handle_[phase] = buffers_->RegisterDeviceBuffer(stats_[phase]);
            if (!stats_handle_[phase].IsValid())
            {
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(stats_[phase]);
                stats_[phase] = nullptr;
                MLogErrorF(ECSCull,"[ClusterLOD] Stats registration failed");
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
            auto release = [this, &retired](::hgl::render::vulkan::Buffer *&buffer, BufferHandle &handle)
            {
                if (!buffer && !handle.IsValid())
                    return;
                if (!buffers_ || !buffer || !handle.IsValid()
                    || buffers_->ReleaseByHandle(
                        buffer->GetHandle(), buffer->GetBufferKind(), "cluster-lod")
                            == scene::BufferReleaseStatus::Failed)
                {
                    MLogErrorF(ECSCull,"[ClusterLOD] Retirement rejected; identity retained");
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
            for (uint32_t phase = 0; phase < 2; ++phase)
                for (uint32_t slot = 0; slot < 1; ++slot)
                {
                    recorded_[phase][slot] = false;
                    recorded_pending_[phase][slot] = false;
                    unknown_[phase][slot] = false;
                }
            frozen_ = false;
        }
        return retired;
    }

    uint64_t ClusterLodSelection::Address(const uint32_t slot, const bool late) const
    {
        return slot < 1u && address_[late]
            ? address_[late] + VkDeviceSize(slot) * kSlotBytes : 0;
    }

    bool ClusterLodSelection::ReadStats(const uint32_t slot, const bool late,
                                       ClusterLodStats &result) const
    {
        if (slot >= 1u || !stats_[late])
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

    bool ClusterLodSelection::Prepare(::hgl::render::vulkan::CommandBuffer *cmd, const uint32_t slot, const bool late)
    {
        if (!cmd || !Address(slot, late))
            return false;
        if (frozen_ || unknown_[late][slot])
        {
            MLogErrorF(ECSCull,"[ClusterLOD] Selection frozen after unknown submission late={} slot={}",
                       late, slot);
            return false;
        }
        // The frame owner has already waited for this frame slot, just as for its CPU arena.
        // Only 64 bytes of host-visible diagnostics are read; no queue submit or wait is added.
        if (recorded_[late][slot])
        {
            ClusterLodStats previous;
            if (!ReadStats(slot, late, previous))
            {
                MLogErrorF(ECSCull,"[ClusterLOD] Completed-slot diagnostics unavailable");
                return false;
            }
            if (previous.overflow || previous.invalid)
            {
                MLogErrorF(ECSCull,"[ClusterLOD] Selection rejected: slot={} late={} overflow={} invalid={} words={}/{}",
                          slot, late, previous.overflow, previous.invalid,
                          previous.allocated_words, kDataWords);
                return false;
            }
        }
        const ::hgl::render::vulkan::FrameDiag use =
            RequireComputeUse(cmd, buffers_, scratch_handle_[late], ::hgl::render::vulkan::ResourceUsage::Write);
        const ::hgl::render::vulkan::FrameDiag stats_use =
            RequireComputeUse(cmd, buffers_, stats_handle_[late], ::hgl::render::vulkan::ResourceUsage::Write);
        if ((use.status != ::hgl::render::vulkan::FrameSubmitStatus::Ok && use.status != ::hgl::render::vulkan::FrameSubmitStatus::Already)
            || (stats_use.status != ::hgl::render::vulkan::FrameSubmitStatus::Ok
                && stats_use.status != ::hgl::render::vulkan::FrameSubmitStatus::Already))
        {
            MLogErrorF(ECSCull,"[ClusterLOD] Resource use rejected: {} / {}", use.reason, stats_use.reason);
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
        return slot < 1u && scratch_[late]
            && words.Resize(static_cast<int>(kSlotBytes / sizeof(uint32_t)))
            && ::hgl::render::vulkan::ReadbackBuffer(scratch_[late], VkDeviceSize(slot) * kSlotBytes,
                                   kSlotBytes, words.GetData());
    }

    bool ClusterLodSelection::Record(::hgl::render::vulkan::CommandBuffer *cmd, const ClusterLodPush &push)
    {
        if (!cmd || !select_ || !finalize_ || !push.scratch || !push.l2w_indices)
            return false;
        if (frozen_)
            return false;
        const bool late = push.instance_offset != 0;
        const uint64_t offset = push.scratch - address_[late];
        if (offset >= kSlotBytes * 1u || offset % kSlotBytes != 0)
        {
            MLogErrorF(ECSCull,"[ClusterLOD] Invalid phase/slot scratch address");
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
        if (unknown_[late][slot])
            return false;
        recorded_pending_[late][slot] = true;
        return true;
    }

    void ClusterLodSelection::CommitSubmission(const ::hgl::render::vulkan::SyncSubmitStatus status)
    {
        if (frozen_)
            return;
        if (status != ::hgl::render::vulkan::SyncSubmitStatus::Submitted
            && status != ::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted)
            frozen_ = true;
        for (uint32_t phase = 0; phase < 2u; ++phase)
            for (uint32_t slot = 0; slot < 1u; ++slot)
            {
                if (!recorded_pending_[phase][slot])
                    continue;
                recorded_pending_[phase][slot] = false;
                if (status == ::hgl::render::vulkan::SyncSubmitStatus::Submitted)
                    recorded_[phase][slot] = true;
                else if (status == ::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted)
                    continue;
                else
                {
                    unknown_[phase][slot] = true;
                    frozen_ = true;
                }
            }
    }

    bool ClusterLodSelection::Declare(FramePassScheduler &scheduler, const uint32_t slot, const bool late)
    {
        constexpr auto stages = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT
                              | VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        constexpr auto access = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT
                              | VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT
                              | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
        return slot < 1u && scratch_[late] && stats_[late]
            && scheduler.DeclareShadowBuffer(scratch_[late], VkDeviceSize(slot) * kSlotBytes,
                                             kSlotBytes, stages, access, true)
            && scheduler.DeclareShadowBuffer(stats_[late], VkDeviceSize(slot) * sizeof(ClusterLodStats),
                sizeof(ClusterLodStats), VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, true);
    }
}
