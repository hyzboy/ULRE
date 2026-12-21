#include<hgl/render/vulkan/VKFramebuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<cstdint>
#include<hgl/render/vulkan/VKImageView.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/type/Smart.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

Framebuffer::Framebuffer(VkDevice dev,VkFramebuffer fb,const VkExtent2D &ext,RenderPass *rp,uint32_t cc,bool depth)
{
    device=dev;
    frame_buffer=fb;
    render_pass=rp;

    extent=ext;
    color_count=cc;
    has_depth=depth;

    attachment_count=color_count;

    if(has_depth)
        ++attachment_count;
}

Framebuffer::~Framebuffer()
{
    Device *owner = Device::FromDevice(device);
    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_FRAMEBUFFER, (uint64_t)(uintptr_t)frame_buffer);

    vkDestroyFramebuffer(device,frame_buffer,nullptr);
}
}//namespace hgl::render::vulkan
