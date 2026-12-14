#pragma once

#include<hgl/vk/buffer/BufferOwner.h>          // defines BufferOwner + DeviceBufferData

#include<string>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk{

/**
 * Layer1: Pure GPU buffer container for UBO / SSBO / plain device buffers.
 *
 * Inherits BufferOwner which holds: VkDevice, DeviceBufferData (VkBuffer+DeviceMemory),
 * IGPUBuffer* staged_source (write routing), and BufferUpdateClass.
 *
 * VertexAttribBuffer, IndexBuffer, IndirectCommandBuffer now inherit BufferOwner
 * directly — they are no longer subclasses of DeviceBuffer.
 *
 * Migration path (Phase 3):
 *   - Prefer GetGPUBuffer()->Write/Map/Unmap over DeviceBuffer::Write/Map/Flush.
 *   - DeviceBuffer::Write/Map/Flush are transitional forwarders; will be removed.
 */
class DeviceBuffer : public BufferOwner
{
private:

    friend class VulkanDevice;
    friend class DebugCaptureQueue;
    uint64_t debug_capture_id=0;

    DeviceBuffer(VkDevice d, const DeviceBufferData &b) : BufferOwner(d, b) { buffer_kind = BufferKind::Device; }

protected:

    // Destructor declared out-of-line so old stale OBJ files that reference
    // the virtual ~DeviceBuffer() symbol can still link against VKBuffer.obj.
    virtual ~DeviceBuffer();

    friend struct BufferLifecycleAccess;

public:
    VkDeviceSize GetBufferSize() const { return buf.size; }
    VkBufferUsageFlags GetUsage() const { return buf.usage; }

    /**
     * 内容范围证明：整条独占分配（逻辑范围 = 分配范围、偏移 0）才允许捕获内容。
     * 子分配/偏移非 0/取值范围小于分配范围的缓冲一律不给证明 ⇒ 捕获 fail-closed；
     * DeviceMemory padding 因 `range` 取逻辑范围而天然被排除在内容之外。
     */
    BufferContentRange GetContentRange() const noexcept override
    {
        const VkDescriptorBufferInfo *info = GetBufferInfo();

        if (!info || buf.size == 0 || info->offset != 0 || info->range != buf.size)
            return BufferContentRange{};

        BufferContentRange range;
        range.offset    = 0;
        range.byte_size = uint64(info->range);
        range.exclusive = true;
        return range;
    }

    /**
     * 内容写入权威：通用 DeviceBuffer 常被当作 SSBO/材质块，**着色器可直接写**，
     * 引擎没有任何可观测回调。只要能力位允许 `STORAGE_BUFFER`，就不得声明无损；
     * 仅当它明确不是存储缓冲（UBO/纯传输目标等）时才认为写入全部受管。
     */
    BufferContentWriteAuthority GetContentWriteAuthority() const noexcept override
    {
        return (buf.usage & VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) != 0
                   ? BufferContentWriteAuthority::ShaderWritable
                   : BufferContentWriteAuthority::CpuManaged;
    }

    // Transitional forwarders — route through staged_source when present.
    // TODO(Phase3c): Remove once VKMemoryAllocator is migrated or isolated.
    // NOTE: [[deprecated]] intentionally NOT on virtual overloads — MSVC changes
    // symbol mangling for deprecated virtuals which breaks linking.
    [[deprecated("Use GetGPUBuffer()->Map(0,GetSize()) instead.")]]
            void *  Map     ();
    virtual void *  Map     (VkDeviceSize start,VkDeviceSize size);
    [[deprecated("Use GetGPUBuffer()->Unmap() instead.")]]
            void    Unmap   ();
    virtual void    Flush   (VkDeviceSize start,VkDeviceSize size);
    virtual void    Flush   (VkDeviceSize size);
        virtual void    FlushRanges(const IGPUBuffer::DirtyRange *ranges,size_t count);

    virtual bool    Write   (const void *ptr,uint32_t start,uint32_t size);
    virtual bool    Write   (const void *ptr,uint32_t size);
    [[deprecated("Use GetGPUBuffer()->Write(ptr,0,GetSize()) instead.")]]
            bool    Write   (const void *ptr);

};//class DeviceBuffer

}//namespace hgl::vk

#include<hgl/vk/VkCompat.h>
