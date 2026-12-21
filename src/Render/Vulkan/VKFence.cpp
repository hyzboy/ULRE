#include<hgl/render/vulkan/VKFence.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

Fence::Fence(VkDevice d,VkFence f,const OSString &fence_name)
    :Object()
    ,device(d)
    ,fence(f)
{
    SetInstanceName(fence_name);
}

Fence::~Fence()
{
    Release();                  //幂等：OnRelease() 完成 VkFence 销毁
}

void Fence::OnRelease()
{
    if(fence==VK_NULL_HANDLE)
        return;

    Device *owner = Device::FromDevice(device);

    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_FENCE, (uint64_t)(uintptr_t)fence);

    vkDestroyFence(device, fence, nullptr);

    fence=VK_NULL_HANDLE;
}

}//namespace hgl::render::vulkan
