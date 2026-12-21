#include"VKTextureLoader.h"
#include<hgl/io/FileInputStream.h>
#include<hgl/scene/texture/TextureMemoryLoader.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/utf.h>

namespace hgl::scene{
template<> void VkTextureLoader<::hgl::render::vulkan::TextureCube,TextureCubeLoader>::OnExtent(VkExtent3D &extent)
{
    extent.width    =file_header.width;
    extent.height   =file_header.height;
    extent.depth    =1;
}

template<> ::hgl::render::vulkan::TextureCube *VkTextureLoader<::hgl::render::vulkan::TextureCube,TextureCubeLoader>::OnCreateTexture(::hgl::render::vulkan::TextureCreateInfo *tci)
{
    return tex_manager->CreateTextureCube(tci);
}

::hgl::render::vulkan::TextureCube *CreateTextureCubeFromFile(TextureManager *tm,const OSString &filename,bool auto_mipmaps)
{
    if(!tm||!tm->GetDevice()||filename.IsEmpty())
        return(nullptr);

    VkTextureLoader<::hgl::render::vulkan::TextureCube,TextureCubeLoader> loader(tm,auto_mipmaps,filename);

    if(!loader.Load(filename))
        return(nullptr);

    return loader.CreateTexture(loader.GetFileHeader(),loader.GetTextureFormat(),loader.GetZeroMipmapBytes());
}

static ::hgl::render::vulkan::TextureCreateInfo *MakeCubeUploadCreateInfo(TextureManager *tm,
                                                       const TextureFileHeader &header,
                                                       const VkFormat format,
                                                       const uint32 mipmap_zero_bytes,
                                                       const uint32 total_bytes,
                                                       const bool auto_mipmaps,
                                                       const OSString &source_name)
{
    const U8String texture_name=source_name.IsEmpty()
        ? U8String((const u8char *)u8"TextureCube")
        : to_u8(source_name.c_str(),source_name.Length());

    ::hgl::render::vulkan::TextureCreateInfo *tci=new ::hgl::render::vulkan::TextureCreateInfo(format,texture_name);
    VkExtent3D extent{header.width,header.height,1};
    tci->extent=extent;
    tci->origin_mipmaps=header.mipmaps;
    tci->mipmap_zero_total_bytes=mipmap_zero_bytes;
    tci->total_bytes=total_bytes;

    if(auto_mipmaps && header.mipmaps<=1)
    {
        if(tm->CheckFormatSupport(format,VK_FORMAT_FEATURE_BLIT_DST_BIT))
        {
            tci->usage |= ::hgl::render::vulkan::ImageUsageFlagBits::eTransferSrc;
            tci->SetAutoMipmaps();
        }
        else
            tci->target_mipmaps=1;
    }
    else
        tci->target_mipmaps=header.mipmaps;

    return tci;
}

uint64 CreateTextureCubeFromStagingAsync(TextureManager *tm,
                                         const void *bytes,
                                         int64 size,
                                         ::hgl::render::vulkan::Buffer *staging,
                                         bool auto_mipmaps,
                                         UploadPriority priority,
                                         uint32 bindless_handle,
                                         void (*callback)(GpuUploadTask *,void *),
                                         void *user_data,
                                         const OSString &source_name)
{
    if(!tm||!bytes||size<=0||!staging)
    {
        if(staging)
            staging->Unmap();
        return 0;
    }

    TextureFileHeader header;
    VkFormat format;
    uint32 zero_bytes,total_bytes;
    const bool decoded=DecodeTextureCubeFromFileBytes(bytes,size,header,format,zero_bytes,total_bytes);
    staging->Unmap();

    if(!decoded)
        return 0;

    ::hgl::render::vulkan::TextureCreateInfo *tci=MakeCubeUploadCreateInfo(tm,header,format,zero_bytes,total_bytes,
                                                        auto_mipmaps,source_name);
    if(!tci)
        return 0;

    tci->SetData(staging,VkExtent3D{header.width,header.height,1});
    tci->data_offset=TextureFileHeaderLength;

    return tm->CreateTextureCubeAsync(tci,priority,bindless_handle,callback,user_data,
                                      /*staging_reclaimed_by_caller=*/true);
}

uint64 CreateTextureCubeFromMemoryAsync(TextureManager *tm,
                                        const void *data,
                                        int64 size,
                                        bool auto_mipmaps,
                                        UploadPriority priority,
                                        uint32 bindless_handle,
                                        void (*callback)(GpuUploadTask *,void *),
                                        void *user_data,
                                        const OSString &source_name)
{
    if(!tm||!data||size<=0)
        return 0;

    TextureFileHeader header;
    VkFormat format;
    uint32 zero_bytes,total_bytes;
    if(!DecodeTextureCubeFromFileBytes(data,size,header,format,zero_bytes,total_bytes))
        return 0;

    ::hgl::render::vulkan::Buffer *staging=tm->CreateTransferSourceBuffer(total_bytes);
    if(!staging)
        return 0;

    void *dst=staging->Map();
    if(!dst)
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
        return 0;
    }
    memcpy(dst,static_cast<const uint8 *>(data)+TextureFileHeaderLength,total_bytes);
    staging->Unmap();

    ::hgl::render::vulkan::TextureCreateInfo *tci=MakeCubeUploadCreateInfo(tm,header,format,zero_bytes,total_bytes,
                                                        auto_mipmaps,source_name);
    if(!tci)
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
        return 0;
    }

    tci->SetData(staging,VkExtent3D{header.width,header.height,1});
    tci->data_offset=0;
    return tm->CreateTextureCubeAsync(tci,priority,bindless_handle,callback,user_data);
}
}//namespace hgl::scene
