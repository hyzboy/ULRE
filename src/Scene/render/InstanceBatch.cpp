#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/render/vulkan/Flags.h>
#include<hgl/render/vulkan/VKObjectNameBuilder.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/type/String.h>

namespace hgl::scene
{
    bool InstanceBatch::UploadToGPU(BufferManager *manager, const char *debug_name,
                                    const uint32_t frame_slot)
    {
        if (!manager)
        {
            MLogErrorF(SceneRender,"[InstanceBatch] UploadToGPU: BufferManager 为空");
            return false;
        }
        if (!IsValidFrameSlot(frame_slot))
        {
            MLogErrorF(SceneRender,"[InstanceBatch] 无效帧槽 {} (总槽数 {})",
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

        const ::hgl::render::vulkan::BufferUsageFlags usage =
            ::hgl::render::vulkan::BufferUsageFlagBits::eStorageBuffer
            | ::hgl::render::vulkan::BufferUsageFlagBits::eShaderDeviceAddress;
        const char *base_name = (debug_name && debug_name[0] != '\0')
                              ? debug_name : "InstanceBatch.Transform";

        if (!slot.buffer.IsValid())
        {
            const AnsiString slot_name = AnsiString(base_name) + ".Slot" + AnsiString::numberOf(frame_slot);
            const ::hgl::render::vulkan::ObjectNameBuilder builder(slot_name.c_str());
            slot.buffer = manager->CreateDeviceBuffer(
                builder,
                usage,
                static_cast<VkDeviceSize>(capacity) * sizeof(ssbo::InstanceTransformRow),
                rows.GetData(),
                ::hgl::render::vulkan::BufferAllocPolicy::Auto,
                ::hgl::render::vulkan::SharingMode::Exclusive);

            if (!slot.buffer.IsValid())
            {
                MLogErrorF(SceneRender,"[InstanceBatch] 创建实例 ring buffer 失败: {} slot={} count={}",
                          base_name, frame_slot, count);
                return false;
            }
        }
        else if (!manager->WriteDeviceBuffer(slot.buffer, rows.GetData(), 0u, byte_size))
        {
            MLogErrorF(SceneRender,"[InstanceBatch] 更新实例 ring buffer 失败 slot={} count={} bytes={}",
                      frame_slot, count, byte_size);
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
            if (!slot.buffer.IsValid())
                continue;

            bool retired = true;
            const BufferReleaseStatus status = manager->ReleaseDeviceBuffer(slot.buffer);
            if (status == BufferReleaseStatus::Failed)
            {
                MLogErrorF(SceneRender,"[InstanceBatch] 释放实例 ring buffer 失败 slot={}{}{}",
                          i, reason ? ": " : "", reason ? reason : "");
                all_ok = false;
                retired = false;
            }
            else
                slot.buffer = BufferHandle{};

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

    bool InstanceBatch::GetDrawSource(BufferManager *manager, uint32_t frame_slot,
                                      InstanceDrawSourceView &out) const
    {
        out = InstanceDrawSourceView{};
        uint64_t address = 0u;
        if (!GetGPUAddress(manager, address, frame_slot))
            return false;
        out.buffer = GetGPUBufferHandle(frame_slot);
        out.device_address = address;
        out.instance_count = GetUploadedCount(frame_slot);
        return out.IsDirectValid();
    }
}//namespace hgl::scene
