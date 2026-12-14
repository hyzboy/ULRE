#include<hgl/vk/Device.h>
#include<hgl/vk/buffer/DeviceMemory.h>
#include<hgl/vk/buffer/StagedBuffer.h>
#include<hgl/vk/PhysicalDevice.h>
#include<cassert>
#include<hgl/vk/VkContractAliases.h>

namespace hgl::vk{

DeviceMemory *Device::CreateMemory(const VkMemoryRequirements &req, MemoryUsage usage, const ObjectNameBuilder &name, const std::source_location &loc, const VkMemoryAllocateFlags alloc_flags)
{
    assert(name.base_name[0] != '\0' && "ERROR: CreateMemory(MemoryUsage) called with empty name! Check the call stack to find where.");
    MemoryPropertyFlags properties;

    switch(usage)
    {
    case MemoryUsage::CPUOnly:
        properties = MemoryPropertyFlagBits::eHostVisible | MemoryPropertyFlagBits::eHostCoherent;
        break;

    case MemoryUsage::GPUOnly:
        properties = MemoryPropertyFlagBits::eDeviceLocal;
        break;

    case MemoryUsage::CPUToGPU:
    {
        // Try HOST_VISIBLE + DEVICE_LOCAL first (ideal for integrated GPU)
        properties = MemoryPropertyFlagBits::eHostVisible
                   | MemoryPropertyFlagBits::eHostCoherent
                   | MemoryPropertyFlagBits::eDeviceLocal;

        // Try to find memory type with all flags
        int index = attr->physical_device->GetMemoryType(req.memoryTypeBits, properties);
        if (index >= 0)
        {
            // Found ideal memory type, use existing CreateMemory
            return CreateMemory(req, properties, alloc_flags, name, loc);
        }

        // Fallback to just HOST_VISIBLE + HOST_COHERENT for discrete GPU
        properties = MemoryPropertyFlagBits::eHostVisible | MemoryPropertyFlagBits::eHostCoherent;
        break;
    }

    case MemoryUsage::GPUToCPU:
        properties = MemoryPropertyFlagBits::eHostVisible | MemoryPropertyFlagBits::eHostCached;
        break;

    case MemoryUsage::ReBAR:
        // Resizable BAR: HOST_VISIBLE + HOST_COHERENT + DEVICE_LOCAL
        // This provides optimal performance when ReBAR is available
        properties = MemoryPropertyFlagBits::eHostVisible
                   | MemoryPropertyFlagBits::eHostCoherent
                   | MemoryPropertyFlagBits::eDeviceLocal;

        // Try to find memory type with all flags
        {
            int index = attr->physical_device->GetMemoryType(req.memoryTypeBits, properties);
            if (index >= 0)
            {
                // ReBAR is available, use it
                return CreateMemory(req, properties, alloc_flags, name, loc);
            }
        }

        // ReBAR not available, fallback to staging pattern (CPUToGPU)
        // This ensures the code still works on systems without ReBAR
        properties = MemoryPropertyFlagBits::eHostVisible | MemoryPropertyFlagBits::eHostCoherent;
        break;

    default:
        properties = MemoryPropertyFlagBits::eHostVisible | MemoryPropertyFlagBits::eHostCoherent;
        break;
    }

    return CreateMemory(req, properties, alloc_flags, name, loc);
}

StagedBuffer *Device::CreateStagedBuffer(const ObjectNameBuilder &name, BufferUsageFlags usage, VkDeviceSize size, const void *data, SharingMode sharing_mode, const std::source_location &loc)
{
    if (size <= 0)
        return nullptr;

    auto make_child_name = [](const ObjectNameBuilder &parent, const char *suffix) -> ObjectNameBuilder
    {
        if (!suffix || suffix[0] == '\0')
            return parent;

        if (parent.base_name[0] == '\0')
            return ObjectNameBuilder(suffix);

        AnsiString full(parent.base_name);
        full += ".";
        full += suffix;
        return ObjectNameBuilder(full);
    };

    // Create staging buffer (CPU accessible)
    BufferCreateInfo staging_info;
    staging_info.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    staging_info.size = size;
    staging_info.queueFamilyIndexCount = 0;
    staging_info.pQueueFamilyIndices = nullptr;
    staging_info.sharingMode = VkSharingMode(sharing_mode);

    VkBuffer staging_buffer;
    if (vkCreateBuffer(attr->device, &staging_info, nullptr, &staging_buffer) != VK_SUCCESS)
        return nullptr;

    VkMemoryRequirements staging_mem_reqs;
    vkGetBufferMemoryRequirements(attr->device, staging_buffer, &staging_mem_reqs);

    ObjectNameBuilder staging_memory_name = make_child_name(name, "StagingMemory");
    DeviceMemory *staging_memory = CreateMemory(staging_mem_reqs, MemoryUsage::CPUToGPU, staging_memory_name);
    if (!staging_memory || !staging_memory->BindBuffer(staging_buffer))
    {
        delete staging_memory;
        vkDestroyBuffer(attr->device, staging_buffer, nullptr);
        return nullptr;
    }


    // Create device buffer (GPU optimal)
    BufferCreateInfo device_info;
    device_info.usage = (usage | BufferUsageFlagBits::eTransferDst).ToMask(); // Add transfer dst bit
    device_info.size = size;
    device_info.queueFamilyIndexCount = 0;
    device_info.pQueueFamilyIndices = nullptr;
    device_info.sharingMode = VkSharingMode(sharing_mode);

    VkBuffer device_buffer;
    if (vkCreateBuffer(attr->device, &device_info, nullptr, &device_buffer) != VK_SUCCESS)
    {
        delete staging_memory;
        vkDestroyBuffer(attr->device, staging_buffer, nullptr);
        return nullptr;
    }

    VkMemoryRequirements device_mem_reqs;
    vkGetBufferMemoryRequirements(attr->device, device_buffer, &device_mem_reqs);

    ObjectNameBuilder device_memory_name = make_child_name(name, "DeviceMemory");
    // BDA usage 的设备侧内存必须带 DEVICE_ADDRESS 分配 flag（vkGetBufferDeviceAddress 前置条件）
    const VkMemoryAllocateFlags device_alloc_flags =
        usage.Has(BufferUsageFlagBits::eShaderDeviceAddress)
            ? VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT : 0;
    DeviceMemory *device_memory = CreateMemory(device_mem_reqs, MemoryUsage::GPUOnly, device_memory_name, loc, device_alloc_flags);
    if (!device_memory || !device_memory->BindBuffer(device_buffer))
    {
        delete device_memory;
        delete staging_memory;
        vkDestroyBuffer(attr->device, device_buffer, nullptr);
        vkDestroyBuffer(attr->device, staging_buffer, nullptr);
        return nullptr;
    }

    ObjectNameBuilder staging_buffer_name = make_child_name(name, "StagingBuffer");
    TrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)staging_buffer,
                staging_buffer_name, loc);

    TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)(uintptr_t)static_cast<VkDeviceMemory>(*staging_memory),
                staging_memory_name, loc);
    ObjectNameBuilder device_buffer_name = make_child_name(name, "Buffer");
    TrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)device_buffer,
                device_buffer_name, loc);

    TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)(uintptr_t)static_cast<VkDeviceMemory>(*device_memory),
                device_memory_name, loc);

    // Create StagedBuffer wrapper
    StagedBuffer *staged_buffer = new StagedBuffer(
        std::string(name.base_name),
        attr->device,
        staging_buffer,
        staging_memory,
        device_buffer,
        device_memory,
        size,
        usage
    );

    // If initial data provided, write it
    if (data)
    {
        staged_buffer->Write(data, 0, size);
    }

    return staged_buffer;
}

StagedBuffer *Device::CreateStagedBuffer(BufferUsageFlags usage, VkDeviceSize size, const void *data, SharingMode sharing_mode, const std::source_location &loc)
{
    return CreateStagedBuffer(ObjectNameBuilder("StagedBuffer"), usage, size, data, sharing_mode, loc);
}

}//namespace hgl::vk
