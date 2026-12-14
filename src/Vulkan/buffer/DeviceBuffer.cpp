#include<hgl/vk/buffer/DeviceBuffer.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include<hgl/vk/DebugCaptureQueue.h>
#include<hgl/vk/VkCompatGraphTypes.h>
#endif

namespace hgl::vk{

// Out-of-line destructor: provides the symbol expected by stale OBJ files compiled
// before VKBuffer.h switched to ~DeviceBuffer() = default.  Cleanup is in BufferOwner.
DeviceBuffer::~DeviceBuffer()
{
#if ULRE_ENABLE_DEBUG_BRIDGE
    if(debug_capture_id)
        DebugCaptureQueue::UnregisterTarget(debug_capture_id);
#endif
}

void *DeviceBuffer::Map()
{
    void *ptr = staged_source
        ? staged_source->Map(0, staged_source->GetSize())
        : (buf.memory ? buf.memory->Map() : nullptr);

    // 映射成功 ⇒ 调用方可能写入：镜像不再代表最新内容。
    if (ptr)
        InvalidateContent();

    return ptr;
}

void *DeviceBuffer::Map(VkDeviceSize start, VkDeviceSize size)
{
    void *ptr = staged_source
        ? staged_source->Map(start, size)
        : (buf.memory ? buf.memory->Map(start, size) : nullptr);

    if (ptr)
        InvalidateContent();

    return ptr;
}

void DeviceBuffer::Unmap()
{
    if(staged_source)
    {
        staged_source->Unmap();
        return;
    }

    if(buf.memory)
        buf.memory->Unmap();
}

void DeviceBuffer::Flush(VkDeviceSize start, VkDeviceSize size)
{
    if(staged_source)
    {
        staged_source->MarkDirty(start, size);
        return;
    }

    if(buf.memory)
        buf.memory->Flush(start, size);
}

void DeviceBuffer::Flush(VkDeviceSize size)
{
    if(staged_source)
    {
        staged_source->MarkDirty(0, size);
        return;
    }

    if(buf.memory)
        buf.memory->Flush(size);
}

void DeviceBuffer::FlushRanges(const IGPUBuffer::DirtyRange *ranges, size_t count)
{
    if(!ranges || count == 0)
        return;

    if(staged_source)
    {
        staged_source->MarkDirtyRanges(ranges, count);
        return;
    }

    if(!buf.memory)
        return;

    const VkDeviceSize total_size = GetSize();
    for(size_t i = 0; i < count; ++i)
    {
        VkDeviceSize offset = ranges[i].offset;
        VkDeviceSize size   = ranges[i].size;

        if(offset >= total_size)
            continue;

        if(size == VK_WHOLE_SIZE || offset + size > total_size)
            size = total_size - offset;

        if(size == 0)
            continue;

        buf.memory->Flush(offset, size);
    }
}

bool DeviceBuffer::Write(const void *ptr, uint32_t start, uint32_t size)
{
    const bool ok = staged_source
        ? staged_source->Write(ptr, (VkDeviceSize)start, (VkDeviceSize)size)
        : (buf.memory ? buf.memory->Write(ptr, start, size) : false);

    // 直接注册为托管载荷的 DeviceBuffer（RegisterDeviceBuffer 路径）在这里就是
    // 写入权威：成功后必须让镜像失效，否则“无损卸载”会恢复旧字节。
    if (ok)
        InvalidateContent();

    return ok;
}

bool DeviceBuffer::Write(const void *ptr, uint32_t size)
{
    const bool ok = staged_source
        ? staged_source->Write(ptr, 0, (VkDeviceSize)size)
        : (buf.memory ? buf.memory->Write(ptr, 0, size) : false);

    if (ok)
        InvalidateContent();

    return ok;
}

bool DeviceBuffer::Write(const void *ptr)
{
    const bool ok = staged_source
        ? staged_source->Write(ptr, 0, staged_source->GetSize())
        : (buf.memory ? buf.memory->Write(ptr) : false);

    if (ok)
        InvalidateContent();

    return ok;
}

}//namespace hgl::vk
