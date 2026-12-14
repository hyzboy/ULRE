#pragma once
#include<hgl/vk/VK.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/detail/TextureLifecycleAccess.h>
#include<hgl/vk/VKTextureCreateInfo.h>

namespace hgl::scene{
template<typename T,typename TL> class VkTextureLoader:public TL
{
protected:

    TextureManager *tex_manager;
    DeviceBuffer *buf;
    T *tex;

    bool auto_mipmaps;
    OSString filename;

public:

    VkTextureLoader(TextureManager *tm,const bool am,const OSString &fn=OSString())
    {
        tex_manager=tm;
        buf=nullptr;
        tex=nullptr;
        auto_mipmaps=am;
        filename=fn;
    }

    virtual ~VkTextureLoader()
    {
        // 未发布回滚：这张纹理由 `tex_manager` 创建并已在册，只能交回它销毁。
        ReleasePendingTexture();
        BufferLifecycleAccess::Destroy(buf);
        buf = nullptr;
    }

    /// 交出未完成加载的纹理（发布前的失败回滚）；已发布/不属于本管理器时如实报错。
    void ReleasePendingTexture()
    {
        if(!tex)
            return;

        if(tex_manager&&!TextureLifecycleAccess::DiscardUnpublished(*tex_manager, static_cast<Texture *>(tex)))
            GLogError(u8"[TextureLoader] 未发布纹理回滚被拒绝（可能已发布，必须走句柄退休）");

        tex=nullptr;
    }

    void *OnBegin(uint32 total_bytes,const VkFormat &tex_format) override
    {
        BufferLifecycleAccess::Destroy(buf);
        buf = nullptr;

        if(!CheckVulkanFormat(tex_format))
            return(nullptr);

        buf=tex_manager->CreateTransferSourceBuffer(total_bytes);

        if(!buf)
            return(nullptr);

        return buf->Map();
    }

    void OnExtent(VkExtent3D &extent);

    T *OnCreateTexture(TextureCreateInfo *);

    bool OnEnd() override
    {
        if(!buf)return(false);
        buf->Unmap();

        return(true);
    }

    DeviceBuffer *GetBuffer(){return buf;}

    TextureCreateInfo *CreateTextureCreateInfo(const TextureFileHeader &tex_file_header,const VkFormat &tex_format,const uint32 top_mipmap_bytes)
    {
        U8String texture_name = filename.IsEmpty() ? U8String((const u8char*)u8"Texture") : to_u8(filename.c_str(), filename.Length());
        TextureCreateInfo *tci=new TextureCreateInfo(tex_format, texture_name);

        VkExtent3D extent;

        OnExtent(extent);

        tci->SetData(buf,extent);
        tci->total_bytes=buf?buf->GetSize():0;

        tci->origin_mipmaps=tex_file_header.mipmaps;

        if(auto_mipmaps&&tex_file_header.mipmaps<=1)
        {
            if(tex_manager->CheckFormatSupport(tex_format,VK_FORMAT_FEATURE_BLIT_DST_BIT))
            {
                tci->usage|=VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                tci->SetAutoMipmaps();
            }
        }
        else
        {
            tci->target_mipmaps=tex_file_header.mipmaps;
        }

        tci->mipmap_zero_total_bytes=top_mipmap_bytes;

        buf=nullptr;
        return tci;
    }

    T *CreateTexture(const TextureFileHeader &tex_file_header,const VkFormat &tex_format,const uint32 top_mipmap_bytes)
    {
        TextureCreateInfo *tci = CreateTextureCreateInfo(tex_file_header, tex_format, top_mipmap_bytes);
        if(!tci)
            return nullptr;

        ReleasePendingTexture();
        tex=OnCreateTexture(tci);

        if(!tex)
            return nullptr;

        T *result=tex;
        tex=nullptr;
        return result;
    }
};//class VkTextureLoader
}//namespace hgl::scene
