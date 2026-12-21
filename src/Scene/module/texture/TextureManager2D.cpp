#include<hgl/scene/module/TextureManager.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/Texture/GenMipmaps.h>
#include<hgl/render/vulkan/VKImageCreateInfo.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/Device.h>
#include"CopyBufferToImage.h"


namespace hgl::scene{

::hgl::render::vulkan::Texture2D *TextureManager::CreateTexture2D(::hgl::render::vulkan::TextureData *tex_data)
{
    if(!tex_data)
        return(nullptr);

    // R2-C：准入已关 ⇒ 不再新建 Vk 纹理。`tex_data` 仍归调用方（与既有失败约定一致）。
    if(!AdmissionsAllowed("TextureManager::CreateTexture2D(TextureData*)"))
        return(nullptr);

    ::hgl::render::vulkan::Texture2D *tex=new ::hgl::render::vulkan::Texture2D(this,AcquireID(),tex_data);

    if(Add(tex)<0)
    {
        // 身份登记失败：不发布这张纹理。tex_data 仍归调用方，不能在回滚时释放。
        tex->DetachData();
        delete tex;
        return(nullptr);
    }

    return tex;
}

void TextureManager::Clear(::hgl::render::vulkan::TextureCreateInfo *tci)
{
    if(!tci)return;

    if(tci->image && tci->owns_image)DestroyImage(tci->image);
    if(tci->image_view)delete tci->image_view;
    if(tci->memory)delete tci->memory;

    delete tci;
}

::hgl::render::vulkan::Texture2D *TextureManager::CreateTexture2D(::hgl::render::vulkan::TextureCreateInfo *tci)
{
    if(!tci)return(nullptr);

    // R2-C：准入已关 ⇒ 拒绝建像。`tci` 归本函数所有（见既有失败分支），按约定释放。
    if(!AdmissionsAllowed("TextureManager::CreateTexture2D(TextureCreateInfo*)"))
    {
        Clear(tci);
        return(nullptr);
    }

    if(tci->extent.width*tci->extent.height<=0)
    {
        Clear(tci);
        return(nullptr);
    }

    if(tci->target_mipmaps==0)
        tci->target_mipmaps=(tci->origin_mipmaps>1?tci->origin_mipmaps:1);

    if(!tci->image)
    {
        ::hgl::render::vulkan::Image2DCreateInfo ici(tci->usage,tci->tiling,tci->format,tci->extent,tci->target_mipmaps);

        uint32_t queue_families[2] = {
            GetDevice()->GetGraphicsFamilyIndex(),
            GetDevice()->GetTransferFamilyIndex()
        };
        if (queue_families[0] != queue_families[1] && queue_families[1] != VK_QUEUE_FAMILY_IGNORED)
        {
            ici.sharingMode = VK_SHARING_MODE_CONCURRENT;
            ici.queueFamilyIndexCount = 2;
            ici.pQueueFamilyIndices = queue_families;
        }

        tci->image=CreateImage(&ici);

        if(!tci->image)
        {
            Clear(tci);
            return(nullptr);
        }

        tci->memory=GetDevice()->CreateMemory(tci->image, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, ::hgl::render::vulkan::ObjectNameBuilder(tci->name.IsEmpty() ? "Texture2DMemory" : (const char*)tci->name.c_str()));
    }

    if(!tci->image_view)
        tci->image_view=::hgl::render::vulkan::CreateImageView2D(GetVkDevice(),tci->format,tci->extent,tci->target_mipmaps,tci->aspect,tci->image);

    ::hgl::render::vulkan::TextureData *tex_data = new ::hgl::render::vulkan::TextureData(tci);
    ::hgl::render::vulkan::Texture2D *tex=CreateTexture2D(tex_data);

    if(!tex)
    {
        delete tex_data;
        Clear(tci);
        return(nullptr);
    }

    if((!tci->buffer)&&tci->pixels&&tci->total_bytes>0)
        tci->buffer=CreateTransferSourceBuffer(tci->total_bytes,tci->pixels);

    if(tci->buffer)
    {
        texture_cmd_buf->Begin();

        if(tci->target_mipmaps==tci->origin_mipmaps)
        {
            if(tci->target_mipmaps<=1)      //本身不含mipmaps，但也不要mipmaps
            {
                CommitTexture2D(tex,tci->buffer->GetBuffer(),VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
            }
            else //本身有mipmaps数据
            {
                CommitTexture2DMipmaps(tex,tci->buffer->GetBuffer(),tci->extent,tci->mipmap_zero_total_bytes);
            }
        }
        else
        if(tci->origin_mipmaps<=1)          //本身不含mipmaps数据,又想要mipmaps
        {
            CommitTexture2D(tex,tci->buffer->GetBuffer(),VK_PIPELINE_STAGE_2_BLIT_BIT);
            ::hgl::render::vulkan::GenerateMipmaps(texture_cmd_buf,tex->GetImage(),tex->GetAspect(),tci->extent,tci->target_mipmaps,1);
        }

        texture_cmd_buf->End();

        if(SubmitTexture(texture_cmd_buf))
            tex->MarkContentChanged();

        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(tci->buffer);
    }

    delete tci;     //"delete tci" is correct,please don't use "Clear(tci)"
    return tex;
}

bool TextureManager::CommitTexture2D(::hgl::render::vulkan::Texture2D *tex,VkBuffer buf,VkPipelineStageFlags2 destinationStage)
{
    if(!tex||buf==VK_NULL_HANDLE)return(false);

    BufferImageCopy buffer_image_copy(tex);

    return CopyBufferToImage2D(tex,buf,&buffer_image_copy,destinationStage);
}

bool TextureManager::CommitTexture2DMipmaps(::hgl::render::vulkan::Texture2D *tex,VkBuffer buf,const VkExtent3D &extent,uint32_t total_bytes)
{
    if(!tex||!buf
      ||extent.width*extent.height<=0)
        return(false);

    const uint32_t miplevel=tex->GetMipLevel();

    AutoDeleteArray<VkBufferImageCopy> buffer_image_copy(miplevel);

    VkDeviceSize offset=0;
    uint32_t level=0;

    uint32_t width=extent.width;
    uint32_t height=extent.height;
    uint32_t rolling_level_bytes = total_bytes;

    buffer_image_copy.zero();

    for(VkBufferImageCopy &bic:buffer_image_copy)
    {
        bic.bufferOffset      = offset;
        bic.bufferRowLength   = 0;
        bic.bufferImageHeight = 0;
        bic.imageSubresource.aspectMask       = tex->GetAspect();
        bic.imageSubresource.mipLevel         = level++;
        bic.imageSubresource.baseArrayLayer   = 0;
        bic.imageSubresource.layerCount       = 1;
        bic.imageOffset.x     = 0;
        bic.imageOffset.y     = 0;
        bic.imageOffset.z     = 0;
        bic.imageExtent.width = width;
        bic.imageExtent.height= height;
        bic.imageExtent.depth = 1;

        const bool can_half_width  = (width  > 1);
        const bool can_half_height = (height > 1);

        uint32_t level_bytes = 0;
        if(::hgl::render::vulkan::IsBlockCompressedFormat(tex->GetFormat()))
        {
            if(!::hgl::render::vulkan::GetBlockCompressedLevelBytes(tex->GetFormat(), width, height, level_bytes))
                return(false);      // 块压缩但字节布局未支持：明确失败，勿按非压缩规则静默推进

            offset += level_bytes;
        }
        else
        {
            if(rolling_level_bytes < 8)
                offset += 8;
            else
                offset += rolling_level_bytes;

            if(can_half_width)  rolling_level_bytes >>= 1;
            if(can_half_height) rolling_level_bytes >>= 1;
        }

        if(can_half_width)  width  >>= 1;
        if(can_half_height) height >>= 1;
    }

    return CopyBufferToImage2D(tex,buf,buffer_image_copy,miplevel,VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
}

bool TextureManager::ChangeTexture2D(::hgl::render::vulkan::Texture2D *tex,::hgl::render::vulkan::Buffer *buf_dev,const ValueArray<Image2DRegion> &ir_list,VkPipelineStageFlags2 destinationStage)
{
    if(!tex||!buf_dev||ir_list.GetCount()<=0)
        return(false);

    const VkBuffer buf=buf_dev->GetBuffer();

    const int ir_count=ir_list.GetCount();
    int count=0;

    AutoDeleteArray<VkBufferImageCopy> buffer_image_copy(ir_count);
    VkBufferImageCopy *tp=buffer_image_copy;

    VkDeviceSize offset=0;

    for(const Image2DRegion &sp:ir_list)
    {
        tp->bufferOffset      = offset;
        tp->bufferRowLength   = 0;
        tp->bufferImageHeight = 0;
        tp->imageSubresource.aspectMask       = tex->GetAspect();
        tp->imageSubresource.mipLevel         = 0;
        tp->imageSubresource.baseArrayLayer   = 0;
        tp->imageSubresource.layerCount       = 1;
        tp->imageOffset.x     = sp.left;
        tp->imageOffset.y     = sp.top;
        tp->imageOffset.z     = 0;
        tp->imageExtent.width = sp.width;
        tp->imageExtent.height= sp.height;
        tp->imageExtent.depth = 1;

        offset+=sp.bytes;
        ++tp;
    }

    texture_cmd_buf->Begin();
    const bool copied=CopyBufferToImage2D(tex,buf,buffer_image_copy,ir_count,destinationStage);
    texture_cmd_buf->End();
    const bool submitted=SubmitTexture(texture_cmd_buf);
    if(copied&&submitted)
        tex->MarkContentChanged();
    return copied&&submitted;
}

bool TextureManager::ChangeTexture2D(::hgl::render::vulkan::Texture2D *tex,::hgl::render::vulkan::Buffer *buf,const RectScope2ui &scope,VkPipelineStageFlags2 destinationStage)
{
    if(!tex||!buf
        ||scope.GetWidth()<=0
        ||scope.GetHeight()<=0
        ||scope.GetRight()>tex->GetWidth()
        ||scope.GetBottom()>tex->GetHeight())
        return(false);

    const VkBuffer vk_buf=buf->GetBuffer();
    BufferImageCopy buffer_image_copy(tex,scope);

    texture_cmd_buf->Begin();
    const bool copied=CopyBufferToImage2D(tex,vk_buf,&buffer_image_copy,1,destinationStage);
    texture_cmd_buf->End();
    const bool submitted=SubmitTexture(texture_cmd_buf);
    if(copied&&submitted)
        tex->MarkContentChanged();
    return copied&&submitted;
}

bool TextureManager::ChangeTexture2D(::hgl::render::vulkan::Texture2D *tex,const void *data,const VkDeviceSize size,const RectScope2ui &scope,VkPipelineStageFlags2 destinationStage)
{
    if(!tex||!data
        ||size<=0
        ||scope.GetWidth()<=0
        ||scope.GetHeight()<=0
        ||scope.GetRight()>tex->GetWidth()
        ||scope.GetBottom()>tex->GetHeight())
        return(false);

    ::hgl::render::vulkan::Buffer *buf=CreateTransferSourceBuffer(size,data);

    bool result=ChangeTexture2D(tex,buf,scope,destinationStage);

    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buf);
    return(result);
}
}//namespace hgl::scene
