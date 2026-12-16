#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/vk/Flags.h>
#include<hgl/vk/VKObjectNameBuilder.h>
#include<hgl/log/Log.h>
#include<hgl/type/String.h>

namespace hgl::scene
{
    bool InstanceBatch::UploadToGPU(BufferManager *manager, const char *debug_name,
                                    const uint32_t frame_slot)
    {
        if (!manager)
        {
            GLogError(u8"[InstanceBatch] UploadToGPU: BufferManager 为空");
            return false;
        }
        if (!IsValidFrameSlot(frame_slot))
        {
            GLogError(u8"[InstanceBatch] 无效帧槽 %u (总槽数 %u)",
                      frame_slot, kGPURingSlotCount);
            return false;
        }

        GPUSlot &slot = gpu_slots[frame_slot];
        if (!NeedsGPUUpload(frame_slot) && (!slot.buffer.IsValid() || GetInstanceCount() != 0u))
            return true;

        if (rows.IsEmpty())
        {
            // 空批无需上传数据；记录本槽版本，保留已有缓冲供后续复用。
            slot.uploaded_count = 0u;
            slot.uploaded_revision = data_revision;
            slot.uploaded = true;
            return true;
        }

        const uint32_t count = static_cast<uint32_t>(rows.GetCount());
        const uint32_t byte_size = count * static_cast<uint32_t>(sizeof(ssbo::InstanceTransformRow));

        const vk::BufferUsageFlags usage =
            vk::BufferUsageFlagBits::eStorageBuffer
            | vk::BufferUsageFlagBits::eShaderDeviceAddress;
        const char *base_name = (debug_name && debug_name[0] != '\0')
                              ? debug_name : "InstanceBatch.Transform";

        if (!slot.buffer.IsValid())
        {
            const AnsiString slot_name = AnsiString(base_name) + ".Slot" + AnsiString::numberOf(frame_slot);
            const vk::ObjectNameBuilder builder(slot_name.c_str());
            slot.buffer = manager->CreateDeviceBuffer(
                builder,
                usage,
                static_cast<VkDeviceSize>(capacity) * sizeof(ssbo::InstanceTransformRow),
                rows.GetData(),
                vk::BufferAllocPolicy::Auto,
                vk::SharingMode::Exclusive);

            if (!slot.buffer.IsValid())
            {
                GLogError(u8"[InstanceBatch] 创建实例 ring buffer 失败: %s slot=%u count=%u",
                          base_name, frame_slot, count);
                return false;
            }
        }
        else if (!manager->WriteDeviceBuffer(slot.buffer, rows.GetData(), 0u, byte_size))
        {
            GLogError(u8"[InstanceBatch] 更新实例 ring buffer 失败 slot=%u count=%u bytes=%u",
                      frame_slot, count, byte_size);
            return false;
        }

        const uint32_t owner_count = static_cast<uint32_t>(instance_shadow_owner_ids.GetCount());
        if (owner_count != count)
        {
            GLogError(u8"[InstanceBatch] 实例 owner 行数与实例行数不一致 slot=%u rows=%u owners=%u",
                      frame_slot, count, owner_count);
            return false;
        }
        const uint32_t owner_byte_size = owner_count * static_cast<uint32_t>(sizeof(render::ShadowOwnerId));
        if (!slot.owner_buffer.IsValid())
        {
            const AnsiString owner_name = AnsiString(base_name) + ".Owner.Slot"
                                        + AnsiString::numberOf(frame_slot);
            const vk::ObjectNameBuilder builder(owner_name.c_str());
            slot.owner_buffer = manager->CreateDeviceBuffer(
                builder,
                usage,
                static_cast<VkDeviceSize>(capacity) * sizeof(render::ShadowOwnerId),
                instance_shadow_owner_ids.GetData(),
                vk::BufferAllocPolicy::Auto,
                vk::SharingMode::Exclusive);

            if (!slot.owner_buffer.IsValid())
            {
                GLogError(u8"[InstanceBatch] 创建实例 owner buffer 失败: %s slot=%u count=%u",
                          base_name, frame_slot, count);
                return false;
            }
        }
        else if (!manager->WriteDeviceBuffer(slot.owner_buffer, instance_shadow_owner_ids.GetData(),
                                             0u, owner_byte_size))
        {
            GLogError(u8"[InstanceBatch] 更新实例 owner buffer 失败 slot=%u count=%u bytes=%u",
                      frame_slot, count, owner_byte_size);
            return false;
        }

        slot.uploaded_count = count;
        slot.uploaded_revision = data_revision;
        slot.uploaded = true;
        return true;
    }

    bool InstanceBatch::ReleaseGPU(BufferManager *manager, const char *reason)
    {
        if (!manager)
            return true;

        bool all_ok = true;
        for (uint32_t i = 0u; i < kGPURingSlotCount; ++i)
        {
            GPUSlot &slot = gpu_slots[i];
            if (!slot.buffer.IsValid() && !slot.owner_buffer.IsValid())
                continue;

            bool retired = true;
            if (slot.buffer.IsValid())
            {
                const BufferReleaseStatus status = manager->ReleaseDeviceBuffer(slot.buffer);
                if (status == BufferReleaseStatus::Failed)
                {
                    GLogError(u8"[InstanceBatch] 释放实例 ring buffer 失败 slot=%u%s%s",
                              i, reason ? ": " : "", reason ? reason : "");
                    all_ok = false;
                    retired = false;
                }
                else
                    slot.buffer = BufferHandle{};
            }
            if (slot.owner_buffer.IsValid())
            {
                const BufferReleaseStatus status = manager->ReleaseDeviceBuffer(slot.owner_buffer);
                if (status == BufferReleaseStatus::Failed)
                {
                    GLogError(u8"[InstanceBatch] 释放实例 owner buffer 失败 slot=%u%s%s",
                              i, reason ? ": " : "", reason ? reason : "");
                    all_ok = false;
                    retired = false;
                }
                else
                    slot.owner_buffer = BufferHandle{};
            }

            // Released / Accepted：调用方不再持有该句柄；Accepted 由退休队列收尾。
            if (retired)
                slot = GPUSlot{};
        }
        return all_ok;
    }

    bool InstanceBatch::GetGPUAddress(BufferManager *manager, uint64_t &out_address,
                                      const uint32_t frame_slot) const
    {
        out_address = 0u;
        if (!manager || !IsValidFrameSlot(frame_slot))
            return false;

        const GPUSlot &slot = gpu_slots[frame_slot];
        if (!slot.buffer.IsValid() || !slot.uploaded
         || slot.uploaded_revision != data_revision
         || slot.uploaded_count == 0u)
            return false;

        out_address = manager->GetDeviceBufferAddressAligned16(slot.buffer).Resolve();
        return out_address != 0u;
    }

    bool InstanceBatch::GetOwnerGPUAddress(BufferManager *manager, uint64_t &out_address,
                                           const uint32_t frame_slot) const
    {
        out_address = 0u;
        if (!manager || !IsValidFrameSlot(frame_slot))
            return false;

        const GPUSlot &slot = gpu_slots[frame_slot];
        if (!slot.owner_buffer.IsValid() || !slot.uploaded
         || slot.uploaded_revision != data_revision
         || slot.uploaded_count != static_cast<uint32_t>(instance_shadow_owner_ids.GetCount())
         || slot.uploaded_count == 0u)
            return false;

        out_address = manager->GetDeviceBufferAddressAligned16(slot.owner_buffer).Resolve();
        return out_address != 0u;
    }
}//namespace hgl::scene
