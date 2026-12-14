#include<hgl/vk/VKSemaphore.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/VkCompatGraphTypes.h>
namespace hgl::vk{
Semaphore::~Semaphore()
{
    VulkanDevice *owner = VulkanDevice::FromDevice(device);
    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)(uintptr_t)sem);

    vkDestroySemaphore(device,sem,nullptr);
}
}//namespace hgl::vk
