#include<hgl/render/vulkan/buffer/StagedBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<string.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

StagedBuffer::StagedBuffer(const std::string &name,
                           VkDevice dev,
                           VkBuffer staging_buf, DeviceMemory *staging_mem,
                           VkBuffer device_buf, DeviceMemory *device_mem,
                           VkDeviceSize size, BufferUsageFlags usage_flags)
    : GPUBuffer(name)
{
    device = dev;
    staging_buffer = staging_buf;
    staging_memory = staging_mem;
    device_buffer = device_buf;
    device_memory = device_mem;
    buffer_size = size;
    usage = usage_flags;

    // Register with the device's GPUBuffer registry
    Device *owner = Device::FromDevice(device);
    if (owner)
        owner->RegisterGPUBuffer(this);
}

StagedBuffer::~StagedBuffer()
{
    Device *owner = Device::FromDevice(device);
    if (owner)
    {
        owner->UnregisterGPUBuffer(this);
        if (staging_buffer)
            owner->UntrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)staging_buffer);
        if (device_buffer)
            owner->UntrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)device_buffer);
        // DeviceMemory owns tracking cleanup for both allocations.
    }

    if (staging_buffer)
        vkDestroyBuffer(device, staging_buffer, nullptr);

    if (device_buffer)
        vkDestroyBuffer(device, device_buffer, nullptr);

    delete staging_memory;
    delete device_memory;
}

bool StagedBuffer::Write(const void *data, VkDeviceSize offset, VkDeviceSize size)
{
    if (!data || !staging_memory)
        return false;

    if (offset + size > buffer_size)
        return false;

    // Write to staging buffer
    if (!staging_memory->Write(data, offset, size))
        return false;

    // Mark as dirty (no queue notification needed — ECS System polls IsDirty)
    MarkDirty(offset, size);

    return true;
}

void * StagedBuffer::Map()
{
    if (!staging_memory)
        return nullptr;

    mapped_offset = 0;
    mapped_size   = buffer_size;

    void *ptr = staging_memory->Map();

    if (ptr)
        NotifyContentWritten();

    return ptr;
}

void * StagedBuffer::Map(VkDeviceSize offset, VkDeviceSize size)
{
    if (!staging_memory)
        return nullptr;

    mapped_offset = offset;
    mapped_size   = size;

    void *ptr = staging_memory->Map(offset, size);

    if (ptr)
        NotifyContentWritten();

    return ptr;
}

void StagedBuffer::Unmap()
{
    if (staging_memory)
    {
        staging_memory->Unmap();
        MarkDirty(mapped_offset, mapped_size);
        mapped_offset = 0;
        mapped_size   = 0;
    }
}

void StagedBuffer::MarkDirty(VkDeviceSize offset, VkDeviceSize size)
{
    TrackDirtyRange(buffer_size, offset, size);
    NotifyContentWritten();
}

void StagedBuffer::MarkDirtyRanges(const DirtyRange *ranges, size_t count)
{
    TrackDirtyRanges(buffer_size, ranges, count);
    NotifyContentWritten();
}

void StagedBuffer::CopyToDevice(VkCommandBuffer cmd)
{
    if (!cmd || !HasTrackedDirty())
        return;

    const auto &dirty_ranges = GetTrackedDirtyRanges();

    if (!dirty_ranges.empty())
    {
        std::vector<VkBufferCopy> copy_regions;
        copy_regions.reserve(dirty_ranges.size());

        for (const auto &range : dirty_ranges)
        {
            VkBufferCopy copy_region = {};
            copy_region.srcOffset = range.offset;
            copy_region.dstOffset = range.offset;
            copy_region.size = range.size;
            copy_regions.push_back(copy_region);
        }

        vkCmdCopyBuffer(cmd, staging_buffer, device_buffer,
                        static_cast<uint32_t>(copy_regions.size()),
                        copy_regions.data());
    }
    else if (GetTrackedDirtySize() > 0)
    {
        VkBufferCopy copy_region = {};
        copy_region.srcOffset = GetTrackedDirtyOffset();
        copy_region.dstOffset = GetTrackedDirtyOffset();
        copy_region.size = GetTrackedDirtySize();

        vkCmdCopyBuffer(cmd, staging_buffer, device_buffer, 1, &copy_region);
    }

    ClearDirty();

    //MLogInfoF(Vulkan,"[StagedBuffer] CopyToDevice buffer={:p} offset={} size={}",
    //         (void *)this,
    //         static_cast<unsigned long long>(copy_region.srcOffset),
    //         static_cast<unsigned long long>(copy_region.size));
}

void StagedBuffer::ClearDirty()
{
    ClearTrackedDirty();
}

}//namespace hgl::render::vulkan
