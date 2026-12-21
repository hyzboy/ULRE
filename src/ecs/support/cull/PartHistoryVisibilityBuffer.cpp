#include <hgl/ecs/support/cull/PartHistoryVisibilityBuffer.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/Macro.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/type/MemoryUtil.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/scene/module/BufferManager.h>



namespace hgl::ecs
{
    namespace
    {
        uint64_t Align16(const uint64_t value)
        {
            return (value + 15u) & ~uint64_t(15u);
        }
    }

    bool PartHistoryVisibilityLayout::Calculate(
        const uint32_t entity_capacity,
        const uint32_t part_row_capacity,
        PartHistoryVisibilityLayout &out)
    {
        out = {};
        if(entity_capacity == 0u || part_row_capacity == 0u)
            return false;

        const uint64_t fast_word_count =
            uint64_t(entity_capacity) * kFastWordsPerEntity;
        const uint64_t overflow_words_per_entity =
            (uint64_t(part_row_capacity) + 31u) / 32u;
        const uint64_t overflow_word_count =
            uint64_t(entity_capacity) * overflow_words_per_entity;
        const uint64_t fast_words_offset = kHeaderBytes;
        const uint64_t overflow_words_offset =
            Align16(fast_words_offset + fast_word_count * sizeof(uint32_t));
        const uint64_t generation_offset =
            Align16(overflow_words_offset + overflow_word_count * sizeof(uint32_t));
        // rh5-cull-history: 模板注册代际（epoch）区，布局与 generation 区同构。
        const uint64_t part_epoch_offset =
            Align16(generation_offset + uint64_t(entity_capacity) * sizeof(uint32_t));
        const uint64_t total_bytes =
            Align16(part_epoch_offset + uint64_t(entity_capacity) * sizeof(uint32_t));

        if(fast_word_count > 0xFFFFFFFFull
           || overflow_words_per_entity > 0xFFFFFFFFull
           || overflow_word_count > 0xFFFFFFFFull
           || total_bytes > 0x7FFFFFFFull)
            return false;

        out.entity_capacity = entity_capacity;
        out.part_row_capacity = part_row_capacity;
        out.fast_word_count = static_cast<uint32_t>(fast_word_count);
        out.overflow_words_per_entity =
            static_cast<uint32_t>(overflow_words_per_entity);
        out.overflow_word_count = static_cast<uint32_t>(overflow_word_count);
        out.fast_words_offset = static_cast<uint32_t>(fast_words_offset);
        out.overflow_words_offset = static_cast<uint32_t>(overflow_words_offset);
        out.generation_offset = static_cast<uint32_t>(generation_offset);
        out.part_epoch_offset = static_cast<uint32_t>(part_epoch_offset);
        out.total_bytes = static_cast<uint32_t>(total_bytes);
        return true;
    }

    bool PartHistoryFrameState::Commit(const bool submission_succeeded,
                                       const bool write_contents_produced)
    {
        if(!submission_succeeded)
            return false;

        if(write_contents_produced)
        {
            read_index ^= 1u;
            valid = true;
        }

        return true;
    }

    void PartHistoryFrameState::Invalidate()
    {
        valid = false;
    }

    bool PartHistoryVisibilityBuffer::Initialize(::hgl::render::vulkan::Device *device,
                                                 scene::BufferManager *buffer_manager,
                                                 const uint32_t entity_capacity,
                                                 const uint32_t part_row_capacity)
    {
        if(initialized_)
        {
            if(device_ == device
               && layout_.entity_capacity == entity_capacity
               && layout_.part_row_capacity == part_row_capacity)
                return true;
        }

        if(initialized_ || buffers_[0] || buffers_[1]
           || handles_[0].IsValid() || handles_[1].IsValid())
        {
            if(!Shutdown())
                return false;
        }

        if(!device || !buffer_manager || !PartHistoryVisibilityLayout::Calculate(
                          entity_capacity,part_row_capacity,layout_))
        {
            MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Invalid device or capacity (entities={} parts={})",
                      entity_capacity,part_row_capacity);
            return false;
        }

        hgl::ValueArray<uint8_t> initial_data;
        if(!initial_data.Resize(static_cast<int>(layout_.total_bytes)))
        {
            MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Cannot allocate {}-byte initialization image",
                      layout_.total_bytes);
            layout_ = {};
            return false;
        }
        hgl::mem_fill(initial_data.GetData(),uint8_t(0),
                      static_cast<size_t>(layout_.total_bytes));

        const PartHistoryVisibilityHeader header{
            layout_.entity_capacity,
            layout_.part_row_capacity,
            layout_.fast_words_offset,
            layout_.overflow_words_offset,
            layout_.generation_offset,
            layout_.total_bytes,
            layout_.overflow_words_per_entity,
            layout_.part_epoch_offset
        };
        const auto *header_bytes = reinterpret_cast<const uint8_t *>(&header);
        for(uint32_t i=0;i<sizeof(header);++i)
            initial_data.GetData()[i] = header_bytes[i];

        device_ = device;
        buffer_manager_ = buffer_manager;

        constexpr ::hgl::render::vulkan::BufferUsageFlags usage =
            ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer
            | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress
            | ::hgl::render::vulkan::BufferUsageFlagBits::eTransferDst;

        for(uint32_t i=0;i<2u;++i)
        {
            const char *name = i == 0u
                             ? "GPUCullSystem.PartHistory[0]"
                             : "GPUCullSystem.PartHistory[1]";
            buffers_[i] = device->CreateBuffer(
                name,usage,layout_.total_bytes,layout_.total_bytes,
                initial_data.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto,::hgl::render::vulkan::SharingMode::Exclusive);
            if(!buffers_[i])
            {
                MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Failed to create ping-pong buffer {}",i);
                Shutdown();
                return false;
            }

            handles_[i] = buffer_manager->RegisterDeviceBuffer(buffers_[i]);
            if(!handles_[i].IsValid())
            {
                hgl::render::vulkan::BufferLifecycleAccess::Destroy(buffers_[i]);
                buffers_[i] = nullptr;
                MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Failed to register buffer {}",i);
                Shutdown();
                return false;
            }

            addresses_[i] =
                buffer_manager->GetDeviceBufferAddressAligned16(handles_[i]).Resolve();
            if(addresses_[i] == 0u)
            {
                MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Buffer {} has no aligned device address",i);
                Shutdown();
                return false;
            }
        }

        frame_state_ = {};
        initialized_ = true;
        write_buffer_cleared_ = false;
        write_contents_produced_ = false;
        frozen_ = false;
        MLogInfoF(ECSCull,"[PartHistoryVisibilityBuffer] Ready: entities={} part_rows={} bytes={}",
                 layout_.entity_capacity,layout_.part_row_capacity,layout_.total_bytes);
        return true;
    }

    bool PartHistoryVisibilityBuffer::Shutdown()
    {
        bool retired_all = true;

        for(uint32_t i=0;i<2u;++i)
        {
            if(!buffers_[i] && !handles_[i].IsValid())
            {
                addresses_[i] = 0u;
                continue;
            }

            if(!buffer_manager_ || !handles_[i].IsValid())
            {
                MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Buffer {} has no valid retirement path; identity retained",i);
                retired_all = false;
                continue;
            }

            const scene::BufferReleaseStatus status =
                buffer_manager_->ReleaseDeviceBuffer(handles_[i]);
            if(status == scene::BufferReleaseStatus::Failed)
            {
                MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Buffer {} retirement rejected; handle retained",i);
                retired_all = false;
                continue;
            }

            buffers_[i] = nullptr;
            handles_[i] = BufferHandle();
            addresses_[i] = 0u;
        }

        addresses_[0] = 0u;
        addresses_[1] = 0u;
        frame_state_ = {};
        initialized_ = false;
        write_buffer_cleared_ = false;
        write_contents_produced_ = false;

        if(!retired_all)
        {
            MLogWarningF(ECSCull,"[PartHistoryVisibilityBuffer] Shutdown incomplete; unresolved buffer identities retained");
            return false;
        }

        device_ = nullptr;
        buffer_manager_ = nullptr;
        layout_ = {};
        frozen_ = false;
        return true;
    }

    bool PartHistoryVisibilityBuffer::RecordClearWriteBuffer(::hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if(frozen_)
        {
            MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Refusing to reuse history frozen by unknown submission");
            return false;
        }
        if(!initialized_ || !cmd || !cmd->IsBegin())
        {
            MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Clear requires initialized buffers and an active command buffer");
            return false;
        }

        const uint32_t write_index = GetWriteIndex();
        const VkBuffer vk = buffer_manager_->GetDeviceVkBuffer(handles_[write_index]);
        const VkDeviceSize offset = PartHistoryVisibilityLayout::kHeaderBytes;
        const VkDeviceSize size = layout_.total_bytes - offset;
        cmd->FillBuffer(vk,offset,size,0u);
        cmd->BufferMemoryBarrier2(vk,
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                  VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT,
                                  offset,size);
        write_buffer_cleared_ = true;
        write_contents_produced_ = false;
        return true;
    }

    bool PartHistoryVisibilityBuffer::MarkWriteContentsProduced()
    {
        if(!initialized_ || frozen_ || !write_buffer_cleared_)
        {
            MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Cannot publish history before clearing the write buffer");
            return false;
        }

        write_contents_produced_ = true;
        return true;
    }

    bool PartHistoryVisibilityBuffer::CommitFrame(const bool submission_succeeded)
    {
        if(!submission_succeeded)
        {
            write_buffer_cleared_ = false;
            write_contents_produced_ = false;
            return frame_state_.Commit(false,false);
        }

        if(write_contents_produced_ && !write_buffer_cleared_)
        {
            MLogErrorF(ECSCull,"[PartHistoryVisibilityBuffer] Refusing to swap an uninitialized write buffer");
            return false;
        }

        const bool committed =
            frame_state_.Commit(true,write_buffer_cleared_ && write_contents_produced_);
        write_buffer_cleared_ = false;
        write_contents_produced_ = false;
        return committed;
    }

    bool PartHistoryVisibilityBuffer::CommitFrameStatus(const ::hgl::render::vulkan::SyncSubmitStatus status)
    {
        if(status==::hgl::render::vulkan::SyncSubmitStatus::Submitted)
            return CommitFrame(true);
        if(status==::hgl::render::vulkan::SyncSubmitStatus::NotSubmitted)
            return CommitFrame(false);
        // Failed/Unknown：驱动可能已执行；既不提交相位也不撤销录制状态，冻结复用。
        frozen_ = true;
        return true;
    }

    void PartHistoryVisibilityBuffer::Invalidate()
    {
        frame_state_.Invalidate();
        write_buffer_cleared_ = false;
        write_contents_produced_ = false;
    }
}
