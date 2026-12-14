#include<hgl/vk/VKSemaphore.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/VkContractAliases.h>
namespace hgl::vk{
Semaphore::~Semaphore()
{
    Device *owner = Device::FromDevice(device);
    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)(uintptr_t)sem);

    vkDestroySemaphore(device,sem,nullptr);
}
}//namespace hgl::vk
