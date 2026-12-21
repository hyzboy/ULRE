#include"VKTextureLoader.h"
#include<hgl/io/FileInputStream.h>
#include<hgl/io/MemoryInputStream.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/texture/TextureMemoryLoader.h>
#include<hgl/scene/vulkan/assets/TextureArrayLayout.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>



namespace hgl::scene{
/**
 * 把已装载进 loader 的 2D 纹理数据提交进 Texture2DArray 的指定层。
 *
 * 拷贝的内容 = 源文件自带的**完整 mip 链**（头里的 mipmaps 即级数），
 * 因此调用前数组的 mip 级数必须已按资产真源建好（CreateTexture2DArray 的 mip_levels）。
 *
 * 级数策略：
 *   * 数组只要 0 级（mip_levels=1）        → 只拷 0 级（源链被截断，行为与旧版一致）
 *   * 源链 >= 数组级数                     → 整链拷入（块压缩格式的唯一路径）
 *   * 源链 = 1 且数组多级 且 非块压缩       → 单级拷入 + 逐级 blit 生成
 *   * 源链 = 1 且数组多级 且 块压缩         → 显式失败（不支持自动生成，须由资产提供）
 *   * 1 < 源链 < 数组级数                  → 显式失败（不混合"拷贝 + 生成"两种来源）
 *
 * 尺寸/格式必须与数组完全一致：拷贝按「数组 extent + 源 buffer 紧密排布」进行，
 * 不一致不是画面对不对的问题，而是静默错位——fail-fast。
 *
 * @param source_name CN: 仅用于日志的来源名(文件路径或空)。 EN: Source name used only in logs (path or empty).
 */
static bool CommitTexture2DLayer(TextureManager *tm,
                                 ::hgl::render::vulkan::Texture2DArray *ta,
                                 const uint32 layer,
                                 VkTextureLoader<::hgl::render::vulkan::Texture2D,Texture2DLoader> &loader,
                                 const OSString &source_name,
                                 const TextureArrayMipPolicy policy)
{
    ::hgl::render::vulkan::Buffer *buf=loader.GetBuffer();

    if(!buf)
        return(false);

    const TextureFileHeader &file_header=loader.GetFileHeader();
    const VkFormat file_format=loader.GetTextureFormat();

    const char *file_format_name=::hgl::render::vulkan::GetVulkanFormatName(file_format)?::hgl::render::vulkan::GetVulkanFormatName(file_format):"unknown";
    const U8String source_u8=source_name.IsEmpty()
                            ?U8String((const u8char *)u8"<memory>")
                            :to_u8(source_name.c_str(),source_name.Length());

    TextureArrayLayout layout;
    layout.width =ta->GetWidth();
    layout.height=ta->GetHeight();
    layout.mipmaps=ta->GetMipLevel();
    layout.format =ta->GetFormat();
    layout.policy =policy;
    MakeTexturePixelFormatFromVulkan(ta->GetFormat(),layout.pixel_format);

    TextureArrayLayerPlan plan;
    TextureArrayLayerError plan_error=TextureArrayLayerError::None;
    const bool can_generate=tm->CheckFormatSupport(ta->GetFormat(),VK_FORMAT_FEATURE_BLIT_DST_BIT);

    if(!PlanTextureArrayLayer(layout,file_header.width,file_header.height,file_format,
                              file_header.mipmaps,can_generate,&plan,&plan_error))
    {
        MLogErrorF(SceneTexture,
                  "[Texture2DArray] layer {} rejected: {} source={}x{} mips={} format={} array={}x{} mips={} policy={} ({})",
                  layer,GetTextureArrayLayerErrorName(plan_error),
                  file_header.width,file_header.height,file_header.mipmaps,file_format_name,
                  ta->GetWidth(),ta->GetHeight(),ta->GetMipLevel(),GetTextureArrayMipPolicyName(policy),
                  source_u8.c_str());
        return(false);
    }

    RectScope2ui scope;
    scope.Width =ta->GetWidth();
    scope.Height=ta->GetHeight();

    if(plan.mode==TextureArrayLayerMode::CopySourceMips)
    {
        if(plan.copy_mips<=1)
            return tm->ChangeTexture2DArray(ta,buf,scope,layer,1);

        return tm->ChangeTexture2DArrayMipmaps(ta,buf,*ta->GetExtent(),
                                               loader.GetZeroMipmapBytes(),layer,1);
    }

    if(!tm->ChangeTexture2DArray(ta,buf,scope,layer,1,VK_PIPELINE_STAGE_TRANSFER_BIT))
        return(false);

    return tm->GenerateTexture2DArrayMipmaps(ta,layer);
}

bool LoadTexture2DLayerFromFile(TextureManager *tm,::hgl::render::vulkan::Texture2DArray *ta,const uint32 layer,const OSString &filename,const TextureArrayMipPolicy policy)
{
    if(!tm||!ta||filename.IsEmpty())
        return(false);

    //注：依然是Texture2D，则非Texture2DArray。因为这里LOAD的是2D纹理，并不是2DArray纹理
    VkTextureLoader<::hgl::render::vulkan::Texture2D,Texture2DLoader> loader(tm,false);

    if(!loader.Load(filename))
        return(false);

    return CommitTexture2DLayer(tm,ta,layer,loader,filename,policy);
}

/**
 * @brief CN: 从内存字节写入 Texture2DArray 指定层。
 *        EN: Write in-memory texture bytes into one layer of a Texture2DArray.
 * @details CN: 与文件版本共用同一套尺寸/格式校验与 mip 策略，只是数据来源换成内存流。
 *          EN: Shares extent/format validation and the mip policy with the file variant;
 *              only the data source differs (a memory stream).
 */
bool LoadTexture2DLayerFromMemory(TextureManager *tm,::hgl::render::vulkan::Texture2DArray *ta,const uint32 layer,const void *data,int64 size,const OSString &source_name)
{
    if(!tm||!ta||!data||size<=0)
        return(false);

    VkTextureLoader<::hgl::render::vulkan::Texture2D,Texture2DLoader> loader(tm,false);

    io::MemoryInputStream stream(const_cast<void *>(data),(int64)size);

    if(!loader.Load(&stream))
        return(false);

    return CommitTexture2DLayer(tm,ta,layer,loader,source_name,TextureArrayMipPolicy::Source);
}

static ::hgl::render::vulkan::TextureCreateInfo *MakeArrayLayerCreateInfo(TextureManager *tm,
                                                       ::hgl::render::vulkan::Texture2DArray *array,
                                                       const TextureFileHeader &header,
                                                       const VkFormat format,
                                                       const uint32 zero_bytes,
                                                       const TextureArrayMipPolicy policy,
                                                       const OSString &source_name,
                                                       uint32 &out_upload_bytes)
{
    out_upload_bytes=0;

    TextureArrayLayout layout;
    layout.width=array->GetWidth();
    layout.height=array->GetHeight();
    layout.mipmaps=array->GetMipLevel();
    layout.format=array->GetFormat();
    layout.policy=policy;
    MakeTexturePixelFormatFromVulkan(layout.format,layout.pixel_format);

    TextureArrayLayerPlan plan;
    TextureArrayLayerError plan_error=TextureArrayLayerError::None;
    const bool can_generate=tm->CheckFormatSupport(array->GetFormat(),VK_FORMAT_FEATURE_BLIT_DST_BIT);
    if(!PlanTextureArrayLayer(layout,header.width,header.height,format,header.mipmaps,
                              can_generate,&plan,&plan_error))
    {
        MLogErrorF(SceneTexture,"[Texture2DArray] async layer rejected: {} policy={}",
                  GetTextureArrayLayerErrorName(plan_error),GetTextureArrayMipPolicyName(policy));
        return nullptr;
    }

    const U8String texture_name=source_name.IsEmpty()
        ? U8String((const u8char *)u8"Texture2DArray")
        : to_u8(source_name.c_str(),source_name.Length());
    ::hgl::render::vulkan::TextureCreateInfo *tci=new ::hgl::render::vulkan::TextureCreateInfo(array->GetFormat(),texture_name);
    tci->extent=VkExtent3D{layout.width,layout.height,1};
    tci->mipmap_zero_total_bytes=zero_bytes;

    if(plan.mode==TextureArrayLayerMode::CopyBaseThenGenerate)
    {
        tci->origin_mipmaps=1;
        tci->target_mipmaps=layout.mipmaps;
        tci->usage |= ::hgl::render::vulkan::ImageUsageFlagBits::eTransferSrc;
        out_upload_bytes=zero_bytes;
    }
    else
    {
        tci->origin_mipmaps=plan.copy_mips;
        tci->target_mipmaps=plan.copy_mips;
        out_upload_bytes=static_cast<uint32>(plan.logical_bytes);
    }

    return tci;
}

uint64 CreateTexture2DArrayLayerFromStagingAsync(TextureManager *tm,
                                                 ::hgl::render::vulkan::Texture2DArray *array,
                                                 uint32 layer,
                                                 const void *bytes,
                                                 int64 size,
                                                 ::hgl::render::vulkan::Buffer *staging,
                                                 TextureArrayMipPolicy policy,
                                                 UploadPriority priority,
                                                 void (*callback)(GpuUploadTask *,void *),
                                                 void *user_data,
                                                 const OSString &source_name)
{
    if(!tm||!array||!bytes||size<=0||!staging)
    {
        if(staging)
            staging->Unmap();
        return 0;
    }

    TextureFileHeader header;
    VkFormat format;
    uint32 zero_bytes,total_bytes;
    const bool decoded=DecodeTexture2DFromFileBytes(bytes,size,header,format,zero_bytes,total_bytes);
    staging->Unmap();
    if(!decoded)
        return 0;

    uint32 upload_bytes=0;
    ::hgl::render::vulkan::TextureCreateInfo *tci=MakeArrayLayerCreateInfo(tm,array,header,format,zero_bytes,policy,
                                                        source_name,upload_bytes);
    if(!tci)
        return 0;

    tci->SetData(staging,VkExtent3D{header.width,header.height,1});
    tci->total_bytes=upload_bytes;
    tci->data_offset=TextureFileHeaderLength;

    return tm->CreateTexture2DArrayLayerAsync(array,layer,tci,priority,callback,user_data,
                                              /*staging_reclaimed_by_caller=*/true);
}

uint64 CreateTexture2DArrayLayerFromMemoryAsync(TextureManager *tm,
                                                ::hgl::render::vulkan::Texture2DArray *array,
                                                uint32 layer,
                                                const void *data,
                                                int64 size,
                                                TextureArrayMipPolicy policy,
                                                UploadPriority priority,
                                                void (*callback)(GpuUploadTask *,void *),
                                                void *user_data,
                                                const OSString &source_name)
{
    if(!tm||!array||!data||size<=0)
        return 0;

    TextureFileHeader header;
    VkFormat format;
    uint32 zero_bytes,total_bytes;
    if(!DecodeTexture2DFromFileBytes(data,size,header,format,zero_bytes,total_bytes))
        return 0;

    uint32 upload_bytes=0;
    ::hgl::render::vulkan::TextureCreateInfo *tci=MakeArrayLayerCreateInfo(tm,array,header,format,zero_bytes,policy,
                                                        source_name,upload_bytes);
    if(!tci)
        return 0;

    if(upload_bytes==0)
    {
        delete tci;
        return 0;
    }

    ::hgl::render::vulkan::Buffer *staging=tm->CreateTransferSourceBuffer(upload_bytes);
    if(!staging)
    {
        delete tci;
        return 0;
    }

    void *dst=staging->Map();
    if(!dst)
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
        delete tci;
        return 0;
    }
    memcpy(dst,static_cast<const uint8 *>(data)+TextureFileHeaderLength,upload_bytes);
    staging->Unmap();

    tci->SetData(staging,VkExtent3D{header.width,header.height,1});
    tci->total_bytes=upload_bytes;
    tci->data_offset=0;
    return tm->CreateTexture2DArrayLayerAsync(array,layer,tci,priority,callback,user_data);
}
}//namespace hgl::scene