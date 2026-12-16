#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/vk/Flags.h>
#include<hgl/vk/VKObjectNameBuilder.h>
#include<hgl/log/Log.h>

namespace hgl::scene
{
    bool InstanceBatch::UploadToGPU(BufferManager *manager, const char *debug_name)
    {
        if (!manager)
        {
            GLogError(u8"[InstanceBatch] UploadToGPU: BufferManager 为空");
            return false;
        }

        if (!gpu_dirty && gpu_buffer.IsValid())
            return true;

        if (rows.IsEmpty())
        {
            // 空批无需 GPU 资源；保留已有缓冲以便后续复用，仅记录本次数据版本。
            uploaded_count = 0u;
            uploaded_revision = data_revision;
            gpu_dirty = false;
            return true;
        }

        const uint32_t count = static_cast<uint32_t>(rows.GetCount());
        const uint32_t byte_size = count * static_cast<uint32_t>(sizeof(ssbo::InstanceTransformRow));

        if (!gpu_buffer.IsValid())
        {
            const vk::BufferUsageFlags usage =
                vk::BufferUsageFlagBits::eStorageBuffer
                | vk::BufferUsageFlagBits::eShaderDeviceAddress;

            const char *name = (debug_name && debug_name[0] != '\0')
                             ? debug_name : "InstanceBatch.Transform";

            const vk::ObjectNameBuilder builder(name);
            gpu_buffer = manager->CreateDeviceBuffer(
                builder,
                usage,
                static_cast<VkDeviceSize>(capacity) * sizeof(ssbo::InstanceTransformRow),
                rows.GetData(),
                vk::BufferAllocPolicy::Auto,
                vk::SharingMode::Exclusive);

            if (!gpu_buffer.IsValid())
            {
                GLogError(u8"[InstanceBatch] 创建实例 storage buffer 失败: %s count=%u",
                          name, count);
                return false;
            }
        }
        else
        {
            if (!manager->WriteDeviceBuffer(gpu_buffer, rows.GetData(), 0u, byte_size))
            {
                GLogError(u8"[InstanceBatch] 更新实例 storage buffer 失败 count=%u bytes=%u",
                          count, byte_size);
                return false;
            }
        }

        uploaded_count = count;
        uploaded_revision = data_revision;
        gpu_dirty = false;
        return true;
    }

    bool InstanceBatch::ReleaseGPU(BufferManager *manager, const char *reason)
    {
        if (!manager || !gpu_buffer.IsValid())
            return true;

        const BufferReleaseStatus status =
            manager->ReleaseDeviceBuffer(gpu_buffer);

        if (status == BufferReleaseStatus::Failed)
        {
            GLogError(u8"[InstanceBatch] 释放实例 storage buffer 失败%s%s",
                      reason ? ": " : "", reason ? reason : "");
            return false;
        }

        // Released / Accepted：调用方不再持有该句柄（Accepted 由退休队列收尾）。
        gpu_buffer = BufferHandle();
        uploaded_count = 0u;
        uploaded_revision = 0u;
        gpu_dirty = true;
        return true;
    }

    bool InstanceBatch::GetGPUAddress(BufferManager *manager, uint64_t &out_address) const
    {
        out_address = 0u;

        if (!manager || !gpu_buffer.IsValid() || gpu_dirty || uploaded_count == 0u)
            return false;

        out_address = manager->GetDeviceBufferAddressAligned16(gpu_buffer).Resolve();
        return out_address != 0u;
    }
}//namespace hgl::scene
