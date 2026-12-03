#include<hgl/common/RenderOptions.h>   // 编译期开关台帐（§2：HGL_VK_DESCRIPTOR_POOL_FALLBACK）
#include<hgl/vk/VKDeviceAttribute.h>
#include<hgl/vk/VKPhysicalDevice.h>
#include<hgl/vk/VKImageView.h>
#include<hgl/vk/VKTexture.h>
#include<hgl/vk/VKSurface.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/sync/Atomic.h>
#include<iostream>

namespace hgl::graph{
namespace
{
    hgl::atom_uint64 next_device_generation{1};
}

void SavePipelineCacheData(VkDevice device,VkPipelineCache cache,const VkPhysicalDeviceProperties &pdp);

VulkanDevAttr::VulkanDevAttr(VulkanInstance *inst,const VulkanPhyDevice *pd,VulkanSurface *s)
{
    instance=inst;
    physical_device=pd;
    surface=s;
    device_generation=next_device_generation++;
}

VulkanDevAttr::~VulkanDevAttr()
{
#ifdef _DEBUG
    if(debug_utils)
        delete debug_utils;
#endif//_DEBUG

    if(pipeline_cache)
    {
        SavePipelineCacheData(device,pipeline_cache,physical_device->GetProperties());
        vkDestroyPipelineCache(device,pipeline_cache,nullptr);
    }

    if(cmd_pool)
    {
        VulkanDevice *owner = VulkanDevice::FromDevice(device);
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_COMMAND_POOL, (uint64_t)(uintptr_t)cmd_pool);
        vkDestroyCommandPool(device,cmd_pool,nullptr);
    }

    if(transfer_cmd_pool && transfer_cmd_pool != cmd_pool)
    {
        VulkanDevice *owner = VulkanDevice::FromDevice(device);
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_COMMAND_POOL, (uint64_t)(uintptr_t)transfer_cmd_pool);
        vkDestroyCommandPool(device,transfer_cmd_pool,nullptr);
    }

#if HGL_VK_DESCRIPTOR_POOL_FALLBACK
    if(desc_pool)
    {
        vkDestroyDescriptorPool(device,desc_pool,nullptr);
        desc_pool = VK_NULL_HANDLE;
    }
#endif

    if(device)
        vkDestroyDevice(device,nullptr);

    if(surface)
        delete surface;
}

int VulkanDevAttr::GetMemoryType(uint32_t typeBits,VkMemoryPropertyFlags properties) const
{
    return physical_device->GetMemoryType(typeBits,properties);
}

}//namespace hgl::graph
