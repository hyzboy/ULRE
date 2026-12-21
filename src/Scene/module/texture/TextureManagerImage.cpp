#include<hgl/scene/module/TextureManager.h>
#include<hgl/render/vulkan/VKImageCreateInfo.h>
#include<hgl/render/vulkan/Device.h>



namespace hgl::scene{
VkImage TextureManager::CreateImage(VkImageCreateInfo *ici)
{
    if(!ici)return(VK_NULL_HANDLE);
    if(!::hgl::render::vulkan::CheckVulkanFormat(ici->format))return(VK_NULL_HANDLE);
    if(ici->extent.width*ici->extent.height*ici->extent.depth*ici->arrayLayers<=0)return(VK_NULL_HANDLE);

    VkImage image;

    if(vkCreateImage(GetVkDevice(),ici, nullptr, &image)!=VK_SUCCESS)
        return(nullptr);

    ::hgl::render::vulkan::Device *owner = ::hgl::render::vulkan::Device::FromDevice(GetVkDevice());
    if (owner)
        owner->TrackObject(VK_OBJECT_TYPE_IMAGE, (uint64_t)(uintptr_t)image, "Image");
    return image;
}

void TextureManager::DestroyImage(VkImage img)
{
    if(img==VK_NULL_HANDLE)return;

    vkDestroyImage(GetVkDevice(),img,nullptr);
}
}//namespace hgl::scene
