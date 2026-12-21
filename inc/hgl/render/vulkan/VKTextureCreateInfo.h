#include<hgl/type/ValueArray.h>
#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{
struct TextureCreateInfo
{
    VkImageViewType     type;

    VkExtent3D          extent;         // For arrays, depth is treated as layers

    VkFormat            format;
    ImageUsageFlags     usage;
    uint32_t            mipmap_zero_total_bytes;
    uint32_t            origin_mipmaps; // Original mipmap count (0/1)
    uint32_t            target_mipmaps; // Target mipmap count; if not equal to origin_mipmaps, ensures no auto-generation of mipmaps
    VkImageAspectFlags  aspect;
    ImageTiling         tiling;

    VkImageLayout       image_layout;

    VkImage             image;          // If no IMAGE, create one; otherwise directly provide image (can be from external source)
    bool                owns_image;     // Whether this texture owns the VkImage lifecycle (false for swapchain images etc.)
    DeviceMemory *      memory;         // Bind memory at the same time

    ImageView *         image_view;     // If no imageview, create one

    void *              pixels;         // If buffer or pixels data exists, use pixels data; otherwise read from buffer
    VkDeviceSize        total_bytes;
    Buffer *      buffer;         // If pixels is also missing, write image data from this buffer
    VkDeviceSize        data_offset;    // Pixel data start offset inside buffer; 0 = buffer starts with pixels
                                        // (Direct-to-Staging: header stays at 0, DMA copies from data_offset)

    U8String            name;           // Texture name for debugging/tracing

public:

    TextureCreateInfo()
    {
        // 逐成员清零：本结构含非平凡成员 U8String name，不能用 mem_zero(*this)
        type                    = VkImageViewType(0);
        extent                  = VkExtent3D{0,0,0};
        format                  = VK_FORMAT_UNDEFINED;
        usage                   = ImageUsageFlags{};
        mipmap_zero_total_bytes = 0;
        origin_mipmaps          = 0;
        target_mipmaps          = 0;
        aspect                  = 0;
        tiling                  = ImageTiling(0);
        image_layout            = VkImageLayout(0);
        image                   = VK_NULL_HANDLE;
        owns_image              = true;
        memory                  = nullptr;
        image_view              = nullptr;
        pixels                  = nullptr;
        total_bytes             = 0;
        buffer                  = nullptr;
        data_offset             = 0;
    }

    TextureCreateInfo(const uint32_t aspect_bit,const VkExtent2D &ext,const VkFormat &fmt,VkImage img,const U8String &n=U8String((const u8char*)u8"Texture")):TextureCreateInfo()
    {
        aspect=aspect_bit;

        extent.width=ext.width;
        extent.height=ext.height;
        extent.depth=1;

        format=fmt;
        image=img;
        owns_image=false;
        name=n;
    }

    TextureCreateInfo(const uint32_t aspect_bit,ImageUsageFlags u,const ImageTiling it,const VkImageLayout il,const U8String &n=U8String((const u8char*)u8"Texture")):TextureCreateInfo()
    {
        aspect=aspect_bit;

        usage=u;
        tiling=it;
        image_layout=il;
        name=n;
    }

    TextureCreateInfo(const uint32_t aspect_bit,const VkFormat &fmt,ImageUsageFlags u,const ImageTiling it,const VkImageLayout il):TextureCreateInfo()
    {
        aspect=aspect_bit;

        format=fmt;
        usage=u;
        tiling=it;
        image_layout=il;
    }

    TextureCreateInfo(const uint32_t aspect_bit,ImageUsageFlags u,const ImageTiling it)
        :TextureCreateInfo(aspect_bit,u,it,
            (tiling==ImageTiling::Optimal?
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                VK_IMAGE_LAYOUT_GENERAL)){}

    TextureCreateInfo(const uint32_t aspect_bit,const VkExtent2D &ext,ImageUsageFlags u,const ImageTiling it)
        :TextureCreateInfo(aspect_bit,u,it)
    {
        extent.width=ext.width;
        extent.height=ext.height;
        extent.depth=1;
    }

    TextureCreateInfo(const uint32_t aspect_bit,const VkFormat &fmt,const VkExtent2D &ext,ImageUsageFlags u,const ImageTiling it,const VkImageLayout il,const U8String &n=U8String((const u8char*)u8"Texture"))
        :TextureCreateInfo(aspect_bit,u,it,il,n)
    {
        format=fmt;
        extent.width=ext.width;
        extent.height=ext.height;
        extent.depth=1;
    }

    TextureCreateInfo(const uint32_t aspect_bit,ImageUsageFlags u)
        :TextureCreateInfo(aspect_bit,u,ImageTiling::Optimal,VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL){}

    TextureCreateInfo(const uint32_t aspect_bit)
        :TextureCreateInfo( aspect_bit,
                            ImageUsageFlagBits::eTransferDst | ImageUsageFlagBits::eSampled,
                            ImageTiling::Optimal,
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL){}

    TextureCreateInfo(const VkFormat fmt,const U8String &n=U8String((const u8char*)u8"Texture")):TextureCreateInfo()
    {
        if(IsDepthStencilFormat(fmt))
            aspect=VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT;
        else
        if(IsDepthFormat(fmt))
            aspect=VK_IMAGE_ASPECT_DEPTH_BIT;
        else
        if(CheckVulkanFormat(fmt))
        {
            aspect=VK_IMAGE_ASPECT_COLOR_BIT;
        }
        else
        {
            aspect=0;
        }

        format=fmt;
        usage = ImageUsageFlagBits::eTransferDst | ImageUsageFlagBits::eSampled;
        name=n;
    }

    TextureCreateInfo(const uint32_t aspect_bits,const VkFormat fmt,const VkExtent2D &ext):TextureCreateInfo(fmt)
    {
        aspect=aspect;

        extent.width=ext.width;
        extent.height=ext.height;
        extent.depth=1;
    }

    bool SetFormat(const VkFormat fmt)
    {
        if(!CheckVulkanFormat(fmt))return(false);

        if(aspect&VK_IMAGE_ASPECT_DEPTH_BIT)
        {
            if(aspect&VK_IMAGE_ASPECT_STENCIL_BIT)
            {
                if(!IsDepthStencilFormat(fmt))return(false);
            }
            else
            {
                if(!IsDepthFormat(fmt))return(false);
            }
        }
        else
        {
            if(aspect&VK_IMAGE_ASPECT_STENCIL_BIT)
                if(!IsStencilFormat(fmt))return(false);
        }

        return(true);
    }

    bool SetData(Buffer *buf,const VkExtent3D &ext)
    {
        if(!buf)return(false);
        if(ext.width<=0||ext.height<=0||ext.depth<=0)return(false);

        buffer=buf;

        extent=ext;

        return(true);
    }

    void SetAutoMipmaps()
    {
        target_mipmaps=hgl::GetMipLevel(extent.width,extent.height,extent.depth);
    }
};//struct TextureCreateInfo

struct ColorTextureCreateInfo:public TextureCreateInfo
{
    ColorTextureCreateInfo(const U8String &n)
        :TextureCreateInfo(   VK_IMAGE_ASPECT_COLOR_BIT,
                              ImageUsageFlagBits::eTransferDst | ImageUsageFlagBits::eSampled,
                              ImageTiling::Optimal,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              n){}

    ColorTextureCreateInfo(const VkFormat format,const VkExtent2D &ext,const U8String &n)
        :TextureCreateInfo(   VK_IMAGE_ASPECT_COLOR_BIT,
                              format,
                              ext,
                              ImageUsageFlagBits::eTransferDst | ImageUsageFlagBits::eSampled,
                              ImageTiling::Optimal,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              n){}

};//struct ColorTextureCreateInfo:public TextureCreateInfo

struct DepthTextureCreateInfo:public TextureCreateInfo
{
    DepthTextureCreateInfo(const U8String &n)
        :TextureCreateInfo(   VK_IMAGE_ASPECT_DEPTH_BIT,
                              ImageUsageFlagBits::eTransferDst | ImageUsageFlagBits::eSampled,
                              ImageTiling::Optimal,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              n){}

    DepthTextureCreateInfo(const VkFormat format,const VkExtent2D &ext,const U8String &n)
        :TextureCreateInfo(   VK_IMAGE_ASPECT_DEPTH_BIT,
                              format,
                              ext,
                              ImageUsageFlagBits::eTransferDst | ImageUsageFlagBits::eSampled,
                              ImageTiling::Optimal,
                              VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                              n){}

};//struct DepthTextureCreateInfo:public TextureCreateInfo

struct DepthStencilTextureCreateInfo:public TextureCreateInfo
{
    DepthStencilTextureCreateInfo():TextureCreateInfo(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT){}
};//struct DepthStencilTextureCreateInfo:public TextureCreateInfo

struct AttachmentTextureCreateInfo:public TextureCreateInfo
{
    AttachmentTextureCreateInfo(const uint32_t aspect_bit,ImageUsageFlags u,const VkImageLayout il,const U8String &n)
        :TextureCreateInfo(aspect_bit,u,ImageTiling::Optimal,il,n){}
};//struct AttachmentTextureCreateInfo:public TextureCreateInfo

struct ColorAttachmentTextureCreateInfo:public AttachmentTextureCreateInfo
{
    ColorAttachmentTextureCreateInfo()
        :AttachmentTextureCreateInfo(   VK_IMAGE_ASPECT_COLOR_BIT,

                                        ImageUsageFlagBits::eColorAttachment
                                        |ImageUsageFlagBits::eTransferSrc
                                        |ImageUsageFlagBits::eTransferDst
                                        |ImageUsageFlagBits::eSampled,

                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        U8String((const u8char*)u8"ColorAttachment")){}

    ColorAttachmentTextureCreateInfo(const VkFormat fmt,const VkExtent3D &ext,const U8String &n=U8String((const u8char*)u8"ColorAttachment")):ColorAttachmentTextureCreateInfo()
    {
        format=fmt;
        extent=ext;
        name=n;
    }

    ColorAttachmentTextureCreateInfo(const VkFormat fmt,const VkExtent2D &ext,const U8String &n=U8String((const u8char*)u8"ColorAttachment")):ColorAttachmentTextureCreateInfo()
    {
        format=fmt;
        extent.width=ext.width;
        extent.height=ext.height;
        extent.depth=1;
        name=n;
    }
};

struct DepthAttachmentTextureCreateInfo:public AttachmentTextureCreateInfo
{
    DepthAttachmentTextureCreateInfo()
        :AttachmentTextureCreateInfo(   VK_IMAGE_ASPECT_DEPTH_BIT,

                                        ImageUsageFlagBits::eDepthStencilAttachment
                                        |ImageUsageFlagBits::eTransferSrc
                                        |ImageUsageFlagBits::eTransferDst
                                        |ImageUsageFlagBits::eSampled,

                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        U8String((const u8char*)u8"DepthAttachment")){}

    DepthAttachmentTextureCreateInfo(const VkFormat fmt,const VkExtent3D &ext,const U8String &n=U8String((const u8char*)u8"DepthAttachment")):DepthAttachmentTextureCreateInfo()
    {
        format=fmt;
        extent=ext;
        name=n;
    }

    DepthAttachmentTextureCreateInfo(const VkFormat fmt,const VkExtent2D &ext,const U8String &n=U8String((const u8char*)u8"DepthAttachment")):DepthAttachmentTextureCreateInfo()
    {
        format=fmt;
        extent.width=ext.width;
        extent.height=ext.height;
        extent.depth=1;
        name=n;
    }
};

struct DepthStencilAttachmentTextureCreateInfo:public AttachmentTextureCreateInfo
{
    DepthStencilAttachmentTextureCreateInfo(const U8String &n)
        :AttachmentTextureCreateInfo(   VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT,

                                        ImageUsageFlagBits::eDepthStencilAttachment
                                        |ImageUsageFlagBits::eTransferSrc
                                        |ImageUsageFlagBits::eTransferDst
                                        |ImageUsageFlagBits::eSampled,

                                        VK_IMAGE_LAYOUT_UNDEFINED,
                                        n){}

    DepthStencilAttachmentTextureCreateInfo(const VkFormat fmt,const VkExtent3D &ext,const U8String &n):DepthStencilAttachmentTextureCreateInfo(n)
    {
        format=fmt;
        extent=ext;
        name=n;
    }

    DepthStencilAttachmentTextureCreateInfo(const VkFormat fmt,const VkExtent2D &ext,const U8String &n):DepthStencilAttachmentTextureCreateInfo(n)
    {
        format=fmt;
        extent.width=ext.width;
        extent.height=ext.height;
        extent.depth=1;
        name=n;
    }
};

struct SwapchainColorTextureCreateInfo:public TextureCreateInfo
{
    SwapchainColorTextureCreateInfo(const VkFormat fmt,const VkExtent2D &ext,VkImage img,const U8String &n=U8String((const u8char*)u8"SwapchainColor"),ImageUsageFlags image_usage=ImageUsageFlags{})
        :TextureCreateInfo(VK_IMAGE_ASPECT_COLOR_BIT,ext,fmt,img,n){usage=image_usage;owns_image=false;}
};//struct SwapchainColorTextureCreateInfo:public TextureCreateInfo

struct SwapchainDepthTextureCreateInfo:public TextureCreateInfo
{
    SwapchainDepthTextureCreateInfo(const VkFormat fmt,const VkExtent2D &ext,const U8String &n=U8String((const u8char*)u8"SwapchainDepth"),const bool transfer_src=false)
        :TextureCreateInfo( VK_IMAGE_ASPECT_DEPTH_BIT,
                            fmt,
                            ext,
                            ImageUsageFlagBits::eDepthStencilAttachment
                                |ImageUsageFlagBits::eSampled
                                |(transfer_src?ImageUsageFlags(ImageUsageFlagBits::eTransferSrc):ImageUsageFlags{}),
                            ImageTiling::Optimal,
                            VK_IMAGE_LAYOUT_UNDEFINED,
                            n){}
};//struct SwapchainColorTextureCreateInfo:public TextureCreateInfo

struct TextureData
{
    DeviceMemory *      memory;
    VkImage             image;
    VkImageLayout       image_layout;
    ImageView *         image_view;
    ImageView *         array_view;     // bindless companion view（惰性创建）：2D=单层2D_ARRAY，Cube=6层CUBE_ARRAY
    uint32              published_base_mip;
    uint32              published_mip_count;
    ValueArray<ImageView *> retired_array_views;
    uint32              miplevel;
    uint32              image_layers;
    ValueArray<VkImageLayout> subresource_layouts;
    uint32              array_view_base_mip;
    uint32              array_view_mip_count;
    VkImageTiling       tiling;
    ImageUsageFlags     usage;
    bool                owns_image;

    /**
     * 两张视图各自的身份（c21-images）。
     *
     * 视图共享同一个 `VkImage` 却各自持有独立 GPU 资源，必须能各自退休；
     * 记录身份使「这块图像的视图还有没有借用在手」可被精确回答（而不是用
     * 全局借用数近似，那会让任意一处借用阻塞全部纹理销毁）。
     * 无所有者（离线工具/单元自建）时保持无效句柄。
     */
    ImageViewHandle     main_view_handle;
    ImageViewHandle     array_view_handle;

public:

    TextureData()
    {
        memory=nullptr; image=VK_NULL_HANDLE; image_layout=VK_IMAGE_LAYOUT_UNDEFINED;
        image_view=nullptr; array_view=nullptr; miplevel=0; tiling=VK_IMAGE_TILING_OPTIMAL;
        usage=ImageUsageFlags{}; owns_image=true; published_base_mip=0; published_mip_count=0;
        image_layers=1; array_view_base_mip=0; array_view_mip_count=0;
        main_view_handle=ImageViewHandle(); array_view_handle=ImageViewHandle();
        retired_array_views.Clear();
    }

    TextureData(const TextureCreateInfo *tci)
    {
        memory      =tci->memory;
        image       =tci->image;
        image_view  =tci->image_view;
        array_view  =nullptr;
        published_base_mip=0;
        published_mip_count=tci->target_mipmaps;
        retired_array_views.Clear();
        miplevel    =tci->target_mipmaps;
        image_layers = tci->image_view ? tci->image_view->GetLayerCount()
            : (tci->extent.depth ? tci->extent.depth : 1);
        array_view_base_mip=0; array_view_mip_count=0;
        if(!image_layers) image_layers=1;
        subresource_layouts.Resize((int)(miplevel*image_layers));
        for(int i=0;i<subresource_layouts.GetCount();++i)
            subresource_layouts[i]=tci->image_layout;
        tiling      =VkImageTiling(tci->tiling);
        usage       =tci->usage;
        owns_image  =tci->owns_image;

        // Creating a VkImage does not transition it; keep the actual initial layout.
        image_layout=tci->image_layout;
    }
};//struct TextureData
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
