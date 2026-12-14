#include<hgl/vk/buffer/ReBarBuffer.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VkCompatGraphTypes.h>

// ReBarBuffer is a header-only-style class; most methods are defined in buffer/ReBarBuffer.h.
// This translation unit exists so the vtable and type_info are emitted in a single .obj,
// and so the destructor can reach VulkanDevice for object-tracking cleanup.

namespace hgl::vk{

ReBarBuffer::~ReBarBuffer()
{
    // ReBarBuffer owns both the VkBuffer and DeviceMemory.  Mirror StagedBuffer:
    // untrack the buffer object before destroying it, otherwise the device's
    // tracked_objects map keeps a stale BUFFER entry and reports a false leak.
    VulkanDevice *owner = VulkanDevice::FromDevice(device);
    if (owner && buffer)
        owner->UntrackObject(VK_OBJECT_TYPE_BUFFER, (uint64_t)(uintptr_t)buffer);

    delete memory;          // ~DeviceMemory untracks the DEVICE_MEMORY allocation.
    if(buffer)
        vkDestroyBuffer(device, buffer, nullptr);
}

}//namespace hgl::vk
