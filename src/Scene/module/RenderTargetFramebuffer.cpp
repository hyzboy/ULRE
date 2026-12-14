#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/vk/VKRenderPass.h>
#include<hgl/vk/VKImageView.h>
#include<hgl/vk/VKFramebuffer.h>
#include<hgl/vk/VKDevice.h>



namespace hgl::scene{
VkFramebuffer CreateVulkanFramebuffer(VkDevice device,vk::RenderPass *rp,const VkExtent2D &extent,VkImageView *attachments,const uint attachmentCount)
{
    vk::FramebufferCreateInfo fb_info;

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

vk::Framebuffer *RenderTargetManager::CreateFBO(vk::RenderPass *rp,vk::ImageView **color_list,const uint color_count,vk::ImageView *depth)
{
    uint att_count=color_count;

    if(depth)++att_count;

    AutoDeleteArray<VkImageView> attachments(att_count);
    VkImageView *ap=attachments;

    if(color_count)
    {
        const ValueArray<VkFormat> &cf_list=rp->GetColorFormat();

        const VkFormat *cf=cf_list.GetData();
        vk::ImageView **iv=color_list;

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

    vk::VulkanDevice *dev = GetDevice();
    if (dev)
    {
        AnsiString name = "Framebuffer_" + AnsiString::numberOf((uint64_t)(uintptr_t)fbo);
        dev->TrackObject(VK_OBJECT_TYPE_FRAMEBUFFER, (uint64_t)(uintptr_t)fbo, vk::ObjectNameBuilder(name).Append(vk::ObjectTypeTag::VKFramebuffer));
    }

    return(new vk::Framebuffer(GetVkDevice(),fbo,extent,rp,color_count,depth));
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

vk::Framebuffer *RenderTargetManager::CreateFBO(vk::RenderPass *rp,vk::ImageView *color,vk::ImageView *depth)
{
    if(!rp)return(nullptr);
    if(!color&&!depth)return(nullptr);

    return CreateFBO(rp,&color,1,depth);
}

vk::Framebuffer *RenderTargetManager::CreateFBO(vk::RenderPass *rp,vk::ImageView *iv)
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
