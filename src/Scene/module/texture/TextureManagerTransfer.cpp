#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include"CopyBufferToImage.h"



namespace hgl::scene{
::hgl::render::vulkan::Buffer *TextureManager::CreateTransferSourceBuffer(const VkDeviceSize size,const void *data,const std::source_location &loc)
{
    if(size<=0||!GetDevice())
        return(nullptr);

    // loc 必须一路透传到跟踪表：staging 泄漏报告要能指回真正的调用点，
    // 否则只能看到通用的 `TransferSrcBuffer` 名字，无法判断谁漏了释放。
    return GetDevice()->CreateBuffer(::hgl::render::vulkan::BufferUsageFlagBits::eTransferSrc,size,data,::hgl::render::vulkan::SharingMode::Exclusive,loc);
}

bool TextureManager::CheckFormatSupport(const VkFormat format,const uint32_t bits,::hgl::render::vulkan::ImageTiling tiling) const
{
    const VkFormatProperties fp=GetFormatProperties(format);

    if(tiling==::hgl::render::vulkan::ImageTiling::Optimal)
        return(fp.optimalTilingFeatures&bits);
    else
        return(fp.linearTilingFeatures&bits);
}

bool TextureManager::CopyBufferToImage(const CopyBufferToImageInfo *info,VkPipelineStageFlags2 destinationStage)
{
    if(!info)
        return(false);

    if(info->bic_count==0)
        return(false);

    texture_cmd_buf->ImageMemoryBarrier2(info->image,
        VK_PIPELINE_STAGE_2_NONE,
        VK_PIPELINE_STAGE_2_COPY_BIT,
        VK_ACCESS_2_NONE,
        VK_ACCESS_2_TRANSFER_WRITE_BIT,
        VK_IMAGE_LAYOUT_UNDEFINED,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        info->isr);

    texture_cmd_buf->CopyBufferToImage(
        info->buffer,
        info->image,
        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        info->bic_count,
        info->bic_list);

    if(destinationStage==VK_PIPELINE_STAGE_2_COPY_BIT || destinationStage==VK_PIPELINE_STAGE_2_BLIT_BIT)
    {
        // 接下来有后续 Blit/Mipmap 处理，由调用者或后续步骤负责转换
    }
    else
    {
        texture_cmd_buf->ImageMemoryBarrier2(info->image,
            VK_PIPELINE_STAGE_2_COPY_BIT,
            destinationStage,
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_ACCESS_2_SHADER_READ_BIT,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
            info->isr);
    }

    return(true);
}

bool TextureManager::CopyBufferToImage(::hgl::render::vulkan::Texture *tex,VkBuffer buf,const VkBufferImageCopy *buffer_image_copy,const int count,const uint32_t base_layer,const uint32_t layer_count,VkPipelineStageFlags2 destinationStage)
{
    if(!tex||buf==VK_NULL_HANDLE)
        return(false);

    CopyBufferToImageInfo info;

    info.image      =tex->GetImage();
    info.buffer     =buf;

    info.isr.aspectMask     =tex->GetAspect();
    info.isr.baseMipLevel   =0;
    info.isr.levelCount     =tex->GetMipLevel();
    info.isr.baseArrayLayer =base_layer;
    info.isr.layerCount     =layer_count;

    info.bic_list           =buffer_image_copy;
    info.bic_count          =count;

    return CopyBufferToImage(&info,destinationStage);
}

bool TextureManager::WaitTextureQueue()
{
    return !texture_queue || texture_queue->WaitLastSubmitFence();
}

bool TextureManager::SubmitTexture(::hgl::render::vulkan::TextureCmdBuffer *cmd_buf)
{
    if(!cmd_buf||!texture_queue)
        return(false);

    const ::hgl::render::vulkan::SubmitResult submit_result=texture_queue->SubmitDetailed(cmd_buf,nullptr,0,nullptr,0);

    if(!submit_result.IsSubmitted())
    {
        MLogErrorF(SceneModule,"[TextureManager] command buffer submission failed reason={} cmd={:p}",
                  submit_result.reason,(void*)(VkCommandBuffer)*cmd_buf);

        if(submit_result.IsDeterministicNotSubmitted())
        {
            const ::hgl::render::vulkan::FrameDiag discard_request=cmd_buf->RequestUseDiscard(submit_result.reason);
            const ::hgl::render::vulkan::FrameDiag discard_result=discard_request.Ok()
                ?cmd_buf->ConfirmUseDiscard(submit_result.reason)
                :discard_request;

            if(!discard_result.Ok())
                MLogErrorF(SceneModule,"[TextureManager] failed to discard unsubmitted command buffer cmd={:p} reason={}",
                          (void*)(VkCommandBuffer)*cmd_buf,discard_result.reason);
        }

        return false;
    }
//    texture_queue->WaitQueue();
    if(!texture_queue->WaitLastSubmitFence(true,UINT64_MAX)
       &&!texture_queue->WaitQueue())
    {
        MLogErrorF(SceneModule,"[TextureManager] command buffer completion wait failed cmd={:p}",
                  (void*)(VkCommandBuffer)*cmd_buf);
        return false;
    }

    return(true);
}
}//namespace hgl::scene
