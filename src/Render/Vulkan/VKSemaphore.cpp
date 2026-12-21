#include<hgl/render/vulkan/VKSemaphore.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{
Semaphore::~Semaphore()
{
    Device *owner = Device::FromDevice(device);
    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_SEMAPHORE, (uint64_t)(uintptr_t)sem);

    vkDestroySemaphore(device,sem,nullptr);
}
}//namespace hgl::render::vulkan
