#include<hgl/graph/module/TextureManager.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/vk/VKImageCreateInfo.h>
#include<hgl/vk/VKCommandBuffer.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/VKDevice.h>
#include"BufferImageCopy2D.h"
namespace hgl::graph{
void GenerateMipmaps(TextureCmdBuffer *texture_cmd_buf,VkImage image,VkImageAspectFlags aspect_mask,VkExtent3D extent,const uint32_t mipLevels,const uint32_t layer_count);

TextureCube *TextureManager::CreateTextureCube(TextureData *tex_data)
{
    if(!tex_data)
        return(nullptr);

    // R2-C：准入已关 ⇒ 不再新建 Vk 立方纹理（`tex_data` 仍归调用方）。
    if(!AdmissionsAllowed("TextureManager::CreateTextureCube(TextureData*)"))
        return(nullptr);

    TextureCube *tex=new TextureCube(this,AcquireID(),tex_data);

    if(Add(tex)<0)
    {
        // 身份登记失败：不发布这张纹理。tex_data 仍归调用方，不能在回滚时释放。
        tex->DetachData();
        delete tex;
        return(nullptr);
    }

    return tex;
}

TextureCube *TextureManager::CreateTextureCube(TextureCreateInfo *tci)
{
    if(!tci)return(nullptr);

    // R2-C：准入已关 ⇒ 拒绝建像。本函数的既有失败分支不释放 `tci`，为不改变所有权
    // 口径，这里同样只返回 nullptr（调用方按失败自行处置）。
    if(!AdmissionsAllowed("TextureManager::CreateTextureCube(TextureCreateInfo*)"))
        return(nullptr);

    if(tci->extent.width*tci->extent.height<=0)return(nullptr);

    if(tci->target_mipmaps==0)
        tci->target_mipmaps=(tci->origin_mipmaps>1?tci->origin_mipmaps:1);

    if(!tci->image)
    {
        ImageCubeCreateInfo ici(tci->usage,tci->tiling,tci->format,tci->extent,tci->target_mipmaps);
        tci->image=CreateImage(&ici);

        if(!tci->image)
        {
            Clear(tci);
            return(nullptr);
        }

        tci->memory=GetDevice()->CreateMemory(tci->image, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT, ObjectNameBuilder(tci->name.IsEmpty() ? "TextureCubeMemory" : (const char*)tci->name.c_str()));
    }

    if(!tci->image_view)
        tci->image_view=CreateImageViewCube(GetVkDevice(),tci->format,tci->extent,tci->target_mipmaps,tci->aspect,tci->image);

    TextureData *tex_data=new TextureData(tci);

    TextureCube *tex=CreateTextureCube(tex_data);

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
                CommitTextureCube(tex,tci->buffer->GetBuffer(),tci->mipmap_zero_total_bytes,VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
            }
            else //本身有mipmaps数据
            {
                CommitTextureCubeMipmaps(tex,tci->buffer->GetBuffer(),tci->extent,tci->mipmap_zero_total_bytes);
            }
        }
        else
            if(tci->origin_mipmaps<=1)          //本身不含mipmaps数据,又想要mipmaps
            {
                CommitTextureCube(tex,tci->buffer->GetBuffer(),tci->mipmap_zero_total_bytes,VK_PIPELINE_STAGE_2_BLIT_BIT);
                GenerateMipmaps(texture_cmd_buf,tex->GetImage(),tex->GetAspect(),tci->extent,tex_data->miplevel,6);
            }
        texture_cmd_buf->End();

        SubmitTexture(texture_cmd_buf);

        BufferLifecycleAccess::Destroy(tci->buffer);
    }

    delete tci;     //"delete tci" is correct,please don't use "Clear(tci)"
    return tex;
}

bool TextureManager::CommitTextureCube(TextureCube *tex,VkBuffer buf,const uint32_t mipmaps_zero_bytes,VkPipelineStageFlags2 destinationStage)
{
    if(!tex||buf==VK_NULL_HANDLE||!mipmaps_zero_bytes)return(false);

    BufferImageCopy buffer_image_copy(tex);

    return CopyBufferToImageCube(tex,buf,&buffer_image_copy,destinationStage);
}

bool TextureManager::CommitTextureCubeMipmaps(TextureCube *tex,VkBuffer buf,const VkExtent3D &extent,uint32_t total_bytes)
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

    buffer_image_copy.zero();

    for(VkBufferImageCopy &bic:buffer_image_copy)
    {
        bic.bufferOffset      = offset;
        bic.bufferRowLength   = 0;
        bic.bufferImageHeight = 0;
        bic.imageSubresource.aspectMask       = tex->GetAspect();
        bic.imageSubresource.mipLevel         = level;
        bic.imageSubresource.baseArrayLayer   = 0;
        bic.imageSubresource.layerCount       = 6;
        bic.imageOffset.x     = 0;
        bic.imageOffset.y     = 0;
        bic.imageOffset.z     = 0;
        bic.imageExtent.width = width;
        bic.imageExtent.height= height;
        bic.imageExtent.depth = 1;

        // 该级在缓冲中占 6 个面的连续空间(每面不足 8 字节补齐到 8),
        // 与 .TexCube 文件的 mip-major 布局(每级 6 面连续)一致
        const VkDeviceSize level_stride=(total_bytes<8)?8:total_bytes;

        offset+=level_stride*6;

        ++level;

        if(width>1){width>>=1;total_bytes>>=1;}
        if(height>1){height>>=1;total_bytes>>=1;}
    }

    return CopyBufferToImageCube(tex,buf,buffer_image_copy,miplevel,VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
}

//bool VulkanDevice::ChangeTexture2D(Texture2D *tex,DeviceBuffer *buf,const ValueArray<Image2DRegion> &ir_list,VkPipelineStageFlags destinationStage)
//{
//    if(!tex||!buf||ir_list.GetCount()<=0)
//        return(false);
//
//    const int ir_count=ir_list.GetCount();
//    int count=0;
//
//    AutoDeleteArray<VkBufferImageCopy> buffer_image_copy(ir_count);
//    VkBufferImageCopy *tp=buffer_image_copy;
//
//    VkDeviceSize offset=0;
//
//    for(const Image2DRegion &sp:ir_list)
//    {
//        tp->bufferOffset      = offset;
//        tp->bufferRowLength   = 0;
//        tp->bufferImageHeight = 0;
//        tp->imageSubresource.aspectMask       = tex->GetAspect();
//        tp->imageSubresource.mipLevel         = 0;
//        tp->imageSubresource.baseArrayLayer   = 0;
//        tp->imageSubresource.layerCount       = 1;
//        tp->imageOffset.x     = sp.left;
//        tp->imageOffset.y     = sp.top;
//        tp->imageOffset.z     = 0;
//        tp->imageExtent.width = sp.width;
//        tp->imageExtent.height= sp.height;
//        tp->imageExtent.depth = 1;
//
//        offset+=sp.bytes;
//        ++tp;
//    }
//
//    texture_cmd_buf->Begin();
//    bool result=CommitTexture2D(tex,buf,buffer_image_copy,ir_count,destinationStage);
//    texture_cmd_buf->End();
//    SubmitTexture(texture_cmd_buf);
//    return result;
//}
//
//bool VulkanDevice::ChangeTexture2D(Texture2D *tex,DeviceBuffer *buf,uint32_t left,uint32_t top,uint32_t width,uint32_t height,VkPipelineStageFlags destinationStage)
//{
//    if(!tex||!buf
//        ||left<0||left+width>tex->GetWidth()
//        ||top<0||top+height>tex->GetHeight()
//        ||width<=0||height<=0)
//        return(false);
//
//    BufferImageCopy buffer_image_copy(tex);
//
//    texture_cmd_buf->Begin();
//    bool result=CommitTexture2D(tex,buf,&buffer_image_copy,1,destinationStage);
//    texture_cmd_buf->End();
//    SubmitTexture(texture_cmd_buf);
//    return result;
//}
//
//bool VulkanDevice::ChangeTexture2D(Texture2D *tex,void *data,uint32_t left,uint32_t top,uint32_t width,uint32_t height,uint32_t size,VkPipelineStageFlags destinationStage)
//{
//    if(!tex||!data
//        ||left<0||left+width>tex->GetWidth()
//        ||top<0||top+height>tex->GetHeight()
//        ||width<=0||height<=0
//        ||size<=0)
//        return(false);
//
//    DeviceBuffer *buf=CreateBuffer(VK_BUFFER_USAGE_TRANSFER_SRC_BIT,size,data);
//
//    bool result=ChangeTexture2D(tex,buf,left,top,width,height,destinationStage);
//
//    delete buf;
//    return(result);
//}
}//namespace hgl::graph
