#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKImageView.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{
Texture::~Texture()
{
    if(owner)
        owner->OnTextureDestroying(this);

    if(!data)return;

    const VkDevice vk_dev = owner ? owner->GetOwnerVkDevice() : VK_NULL_HANDLE;

    if(data->image && vk_dev != VK_NULL_HANDLE)
    {
        // 登记对称：`TrackTexture` 在 `TextureManager::Add` 里对每个 Texture 都登记了
        // VkImage，因此销毁时必须对称注销——包括 `owns_image=false` 的交换链 color 附件
        //（它归 `VkSwapchain` 所有，由 vkDestroySwapchainKHR 统一销毁，wrapper 不销毁它，
        // 但登记仍然挂在 wrapper 生命周期上）。此前只对 owns_image 注销，导致关闭报告里
        // 恒有「与交换链图像数相同的 VkImage 存活」假阳性。
        Device *owner = Device::FromDevice(vk_dev);
        if (owner)
            owner->UntrackObject(VK_OBJECT_TYPE_IMAGE, (uint64_t)(uintptr_t)data->image);
    }

    if(data->array_view)
    {
        // c21-images：视图有独立身份，必须经所有者释放（无借用则当场销毁，
        // 借用中则推迟到最后一个归还者）。无所有者（离线工具）⇒ 保持原行为。
        if(!owner || !owner->ReleaseImageView(data->array_view))
            delete data->array_view;

        data->array_view = nullptr;
    }

    if(data->image_view)
    {
        if(!owner || !owner->ReleaseImageView(data->image_view))
            delete data->image_view;

        data->image_view = nullptr;
    }

    for(int i=0;i<data->retired_array_views.GetCount();++i)
    {
        ImageView *old=data->retired_array_views[i];
        if(!old) continue;
        if(!owner || !owner->ReleaseImageView(old))
            delete old;
    }
    data->retired_array_views.Clear();

    if(data->image && vk_dev != VK_NULL_HANDLE && data->owns_image)
        vkDestroyImage(vk_dev, data->image, nullptr);

    if(data->memory)
    {
        delete data->memory;
    }

    delete data;
    data = nullptr;
}

VkImageView TextureCube::GetBindlessArrayView()
{
    if(!data||!data->image_view)
        return VK_NULL_HANDLE;

    if(data->array_view && data->array_view_base_mip==data->published_base_mip
        && data->array_view_mip_count==data->published_mip_count)
        return data->array_view->GetImageView();
    if(data->array_view)
    {
        data->retired_array_views.Add(data->array_view);
        data->array_view=nullptr;
    }

    VkExtent3D ext = data->image_view->GetExtent();
    ext.depth      = 1;
    data->array_view_base_mip=data->published_base_mip;
    data->array_view_mip_count=data->published_mip_count;

    data->array_view = CreateImageView(owner->GetOwnerVkDevice(),VK_IMAGE_VIEW_TYPE_CUBE_ARRAY,
                                                data->image_view->GetFormat(),ext,
                                                data->miplevel,data->image_view->GetAspectFlags(),
                                                data->image,true,data->published_base_mip,data->published_mip_count);

    if(owner && data->array_view)
        data->array_view_handle = owner->RegisterImageView(data->array_view);   // c21-images

    MLogInfoF(Vulkan,"[CubeView] tex={:p} device={:p} view={:p} image={:p} mips={}",
             (const void *)this,
             (const void *)owner->GetOwnerVkDevice(),
             (const void *)(data->array_view?data->array_view->GetImageView():VK_NULL_HANDLE),
             (const void *)data->image,
             data->miplevel);

    return data->array_view ? data->array_view->GetImageView() : VK_NULL_HANDLE;
}

VkImageView Texture2D::GetBindlessArrayView()
{
    if(!data||!data->image_view)
        return VK_NULL_HANDLE;

    if(data->array_view && data->array_view_base_mip==data->published_base_mip
        && data->array_view_mip_count==data->published_mip_count)
        return data->array_view->GetImageView();
    if(data->array_view)
    {
        data->retired_array_views.Add(data->array_view);
        data->array_view=nullptr;
    }

    VkExtent3D ext = data->image_view->GetExtent();
    ext.depth      = 1;      // 单层 2D_ARRAY view（layerCount = ext.depth）
    data->array_view_base_mip=data->published_base_mip;
    data->array_view_mip_count=data->published_mip_count;

    // sampled_usage=true：本视图专供 bindless 采样，深度模板格式必须只保留 DEPTH
    // aspect（VUID-VkDescriptorImageInfo-imageView-01976），否则采样行为未定义。
    // 附件视图（data->image_view）仍保持 DEPTH|STENCIL，两者互不影响。
    data->array_view = CreateImageView(owner->GetOwnerVkDevice(),VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                                              data->image_view->GetFormat(),
                                              ext,data->miplevel,
                                              data->image_view->GetAspectFlags(),
                                              data->image,true,data->published_base_mip,data->published_mip_count);

    if(owner && data->array_view)
        data->array_view_handle = owner->RegisterImageView(data->array_view);   // c21-images

    return data->array_view ? data->array_view->GetImageView() : VK_NULL_HANDLE;
}

VkImageView Texture2DArray::GetBindlessArrayView()
{
    if(!data||!data->image_view||!owner)
        return VK_NULL_HANDLE;
    if(data->array_view && data->array_view_base_mip==data->published_base_mip
        && data->array_view_mip_count==data->published_mip_count)
        return data->array_view->GetImageView();
    if(data->array_view)
    {
        data->retired_array_views.Add(data->array_view);
        data->array_view=nullptr;
    }
    VkExtent3D ext=data->image_view->GetExtent();
    ext.depth=data->image_layers;
    data->array_view_base_mip=data->published_base_mip;
    data->array_view_mip_count=data->published_mip_count;
    data->array_view=CreateImageView(owner->GetOwnerVkDevice(),VK_IMAGE_VIEW_TYPE_2D_ARRAY,
        data->image_view->GetFormat(),ext,data->miplevel,data->image_view->GetAspectFlags(),
        data->image,true,data->published_base_mip,data->published_mip_count);
    if(data->array_view)
        data->array_view_handle=owner->RegisterImageView(data->array_view);
    return data->array_view ? data->array_view->GetImageView() : VK_NULL_HANDLE;
}
}//namespace hgl::render::vulkan
