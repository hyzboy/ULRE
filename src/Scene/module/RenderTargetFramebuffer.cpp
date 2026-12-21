#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/VKImageView.h>
#include<hgl/render/vulkan/VKFramebuffer.h>
#include<hgl/render/vulkan/Device.h>



namespace hgl::scene{
VkFramebuffer CreateVulkanFramebuffer(VkDevice device,::hgl::render::vulkan::RenderPass *rp,const VkExtent2D &extent,VkImageView *attachments,const uint attachmentCount)
{
    ::hgl::render::vulkan::FramebufferCreateInfo fb_info;

    fb_info.renderPass      = rp->GetVkRenderPass();
    fb_info.attachmentCount = attachmentCount;
    fb_info.pAttachments    = attachments;
    fb_info.width           = extent.width;
    fb_info.height          = extent.height;
    fb_info.layers          = 1;

    VkFramebuffer fb;

    if(vkCreateFramebuffer(device,&fb_info,nullptr,&fb)!=VK_SUCCESS)
        return(nullptr);

    return fb;
}

::hgl::render::vulkan::Framebuffer *RenderTargetManager::CreateFBO(::hgl::render::vulkan::RenderPass *rp,::hgl::render::vulkan::ImageView **color_list,const uint color_count,::hgl::render::vulkan::ImageView *depth)
{
    uint att_count=color_count;

    if(depth)++att_count;

    AutoDeleteArray<VkImageView> attachments(att_count);
    VkImageView *ap=attachments;

    if(color_count)
    {
        const ValueArray<VkFormat> &cf_list=rp->GetColorFormat();

        const VkFormat *cf=cf_list.GetData();
        ::hgl::render::vulkan::ImageView **iv=color_list;

        for(uint i=0;i<color_count;i++)
        {
            if(*cf!=(*iv)->GetFormat())
                return(nullptr);

            *ap=(*iv)->GetImageView();

            ++ap;
            ++cf;
            ++iv;
        }
    }

    VkExtent2D extent;

    if(depth)
    {
        if(rp->GetDepthFormat()!=depth->GetFormat())
        {
            delete[] attachments;
            return(nullptr);
        }

        attachments[color_count]=depth->GetImageView();

        extent.width=depth->GetExtent().width;
        extent.height=depth->GetExtent().height;
    }
    else
    {
        extent.width=color_list[0]->GetExtent().width;
        extent.height=color_list[0]->GetExtent().height;
    }

    VkFramebuffer fbo=CreateVulkanFramebuffer(GetVkDevice(),rp,extent,attachments,att_count);

    if(!fbo)
        return(nullptr);

    ::hgl::render::vulkan::Device *dev = GetDevice();
    if (dev)
    {
        AnsiString name = "Framebuffer_" + AnsiString::numberOf((uint64_t)(uintptr_t)fbo);
        dev->TrackObject(VK_OBJECT_TYPE_FRAMEBUFFER, (uint64_t)(uintptr_t)fbo, ::hgl::render::vulkan::ObjectNameBuilder(name).Append(::hgl::render::vulkan::ObjectTypeTag::VKFramebuffer));
    }

    return(new ::hgl::render::vulkan::Framebuffer(GetVkDevice(),fbo,extent,rp,color_count,depth));
}
//
//Framebuffer *RenderTargetManager::CreateFBO(RenderPass *rp,ValueArray<ImageView *> &color,ImageView *depth)
//{
//    if(!rp)return(nullptr);
//
//    if(rp->GetColorFormat().GetCount()!=color.GetCount())return(nullptr);
//
//    if(color.GetCount()==0&&!depth)return(nullptr);
//
//    return CreateFBO(rp,color.GetData(),color.GetCount(),depth);
//}

::hgl::render::vulkan::Framebuffer *RenderTargetManager::CreateFBO(::hgl::render::vulkan::RenderPass *rp,::hgl::render::vulkan::ImageView *color,::hgl::render::vulkan::ImageView *depth)
{
    if(!rp)return(nullptr);
    if(!color&&!depth)return(nullptr);

    return CreateFBO(rp,&color,1,depth);
}

::hgl::render::vulkan::Framebuffer *RenderTargetManager::CreateFBO(::hgl::render::vulkan::RenderPass *rp,::hgl::render::vulkan::ImageView *iv)
{
    if(!rp)return(nullptr);
    if(!iv)return(nullptr);

    if(iv->hasColor())
        return CreateFBO(rp,&iv,1,nullptr);
    else
    if(iv->hasDepth())
        return CreateFBO(rp,nullptr,0,iv);
    else
        return nullptr;
}
}//namespace hgl::scene
