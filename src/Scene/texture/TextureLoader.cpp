#include<hgl/log/LogModules.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/type/Str.Copy.h>
#include<hgl/utf.h>

namespace hgl::scene
{
    namespace
    {
        struct VulkanCompressionFormat
        {
            TextureCompressionFormat file_format;
            VkFormat vk_format;
        };

        constexpr VulkanCompressionFormat compression_formats[] =
        {
            {TextureCompressionFormat::BC1RGB,   PF_BC1_RGBUN},
            {TextureCompressionFormat::BC1RGBA,  PF_BC1_RGBAUN},
            {TextureCompressionFormat::BC2,      PF_BC2UN},
            {TextureCompressionFormat::BC3,      PF_BC3UN},
            {TextureCompressionFormat::BC4,      PF_BC4UN},
            {TextureCompressionFormat::BC5,      PF_BC5UN},
            {TextureCompressionFormat::BC6H,     PF_BC6UF},
            {TextureCompressionFormat::BC6H_SF,  PF_BC6SF},
            {TextureCompressionFormat::BC7,      PF_BC7UN},
        };
    }

    struct VulkanTexturePixelFormat
    {
        VkFormat                format;

        uint8                   channels;   //颜色通道数
        char                    colors[4];
        uint8                   bits[4];
        ::hgl::render::vulkan::VulkanBaseType          type;
    };//

    constexpr VulkanTexturePixelFormat pf_list[]=
    {
        { PF_RGBA4,      4,{'R','G','B','A'},{ 4, 4, 4, 4},::hgl::render::vulkan::VulkanBaseType::UNORM},      //Android 部分不支持
        { PF_BGRA4,      4,{'B','G','R','A'},{ 4, 4, 4, 4},::hgl::render::vulkan::VulkanBaseType::UNORM},      //ios不支持这个
        {UPF_RGB565,     3,{'R','G','B', 0 },{ 5, 6, 5, 0},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_A1RGB5,     4,{'A','R','G','B'},{ 1, 5, 5, 5},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_R8,         1,{'R', 0 , 0 , 0 },{ 8, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_RG8,        2,{'R','G', 0 , 0 },{ 8, 8, 0, 0},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_RGBA8,      4,{'R','G','B','A'},{ 8, 8, 8, 8},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_RGBA8S,     4,{'R','G','B','A'},{ 8, 8, 8, 8},::hgl::render::vulkan::VulkanBaseType::SNORM},
        {UPF_RGBA8U,     4,{'R','G','B','A'},{ 8, 8, 8, 8},::hgl::render::vulkan::VulkanBaseType::UINT},
        {UPF_RGBA8I,     4,{'R','G','B','A'},{ 8, 8, 8, 8},::hgl::render::vulkan::VulkanBaseType::SINT},
        {UPF_ABGR8,      4,{'A','B','G','R'},{ 8, 8, 8, 8},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_A2BGR10,    4,{'A','B','G','R'},{ 2,10,10,10},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_R16,        1,{'R', 0 , 0 , 0 },{16, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_R16U,       1,{'R', 0 , 0 , 0 },{16, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::UINT},
        {UPF_R16I,       1,{'R', 0 , 0 , 0 },{16, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::SINT},
        {UPF_R16F,       1,{'R', 0 , 0 , 0 },{16, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::SFLOAT},
        {UPF_RG16,       2,{'R','G', 0 , 0 },{16,16, 0, 0},::hgl::render::vulkan::VulkanBaseType::UNORM},
        {UPF_RG16U,      2,{'R','G', 0 , 0 },{16,16, 0, 0},::hgl::render::vulkan::VulkanBaseType::UINT},
        {UPF_RG16I,      2,{'R','G', 0 , 0 },{16,16, 0, 0},::hgl::render::vulkan::VulkanBaseType::SINT},
        {UPF_RG16F,      2,{'R','G', 0 , 0 },{16,16, 0, 0},::hgl::render::vulkan::VulkanBaseType::SFLOAT},
        { PF_RGBA16UN,   4,{'R','G','B','A'},{16,16,16,16},::hgl::render::vulkan::VulkanBaseType::UNORM},
        { PF_RGBA16SN,   4,{'R','G','B','A'},{16,16,16,16},::hgl::render::vulkan::VulkanBaseType::SNORM},
        {UPF_RGBA16U,    4,{'R','G','B','A'},{16,16,16,16},::hgl::render::vulkan::VulkanBaseType::UINT},
        {UPF_RGBA16I,    4,{'R','G','B','A'},{16,16,16,16},::hgl::render::vulkan::VulkanBaseType::SINT},
        {UPF_RGBA16F,    4,{'R','G','B','A'},{16,16,16,16},::hgl::render::vulkan::VulkanBaseType::SFLOAT},
        {UPF_R32U,       1,{'R', 0 , 0 , 0 },{32, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::UINT},
        {UPF_R32I,       1,{'R', 0 , 0 , 0 },{32, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::SINT},
        {UPF_R32F,       1,{'R', 0 , 0 , 0 },{32, 0, 0, 0},::hgl::render::vulkan::VulkanBaseType::SFLOAT},
        {UPF_RG32U,      2,{'R','G', 0 , 0 },{32,32, 0, 0},::hgl::render::vulkan::VulkanBaseType::UINT},
        {UPF_RG32I,      2,{'R','G', 0 , 0 },{32,32, 0, 0},::hgl::render::vulkan::VulkanBaseType::SINT},
        {UPF_RG32F,      2,{'R','G', 0 , 0 },{32,32, 0, 0},::hgl::render::vulkan::VulkanBaseType::SFLOAT},
        { PF_RGB32U,     3,{'R','G','B', 0 },{32,32,32, 0},::hgl::render::vulkan::VulkanBaseType::UINT},
        { PF_RGB32I,     3,{'R','G','B', 0 },{32,32,32, 0},::hgl::render::vulkan::VulkanBaseType::SINT},
        { PF_RGB32F,     3,{'R','G','B', 0 },{32,32,32, 0},::hgl::render::vulkan::VulkanBaseType::SFLOAT},
        {UPF_RGBA32U,    4,{'R','G','B','A'},{32,32,32,32},::hgl::render::vulkan::VulkanBaseType::UINT},
        {UPF_RGBA32I,    4,{'R','G','B','A'},{32,32,32,32},::hgl::render::vulkan::VulkanBaseType::SINT},
        {UPF_RGBA32F,    4,{'R','G','B','A'},{32,32,32,32},::hgl::render::vulkan::VulkanBaseType::SFLOAT},
        {UPF_B10GR11UF,  3,{'B','G','R', 0 },{10,11,11, 0},::hgl::render::vulkan::VulkanBaseType::UFLOAT}
    };

    constexpr uint VulkanTexturePixelFormatCount=sizeof(pf_list)/sizeof(VulkanTexturePixelFormat);

    const VkFormat GetVulkanFormat(const TexPixelFormat &tpf)
    {
        const VulkanTexturePixelFormat *pf=pf_list;

        for(uint i=0;i<VulkanTexturePixelFormatCount;i++,++pf)
        {
            if(tpf.channels!=pf->channels)continue;
            if(tpf.datatype!=(uint8)pf->type)continue;

            if(tpf.colors[0]!=pf->colors[0])continue;
            if(tpf.colors[1]!=pf->colors[1])continue;
            if(tpf.colors[2]!=pf->colors[2])continue;
            if(tpf.colors[3]!=pf->colors[3])continue;

            if(tpf.bits[0]!=pf->bits[0])continue;
            if(tpf.bits[1]!=pf->bits[1])continue;
            if(tpf.bits[2]!=pf->bits[2])continue;
            if(tpf.bits[3]!=pf->bits[3])continue;

            return pf->format;
        }

        return VK_FORMAT_UNDEFINED;
    }

    VkFormat GetTextureFormatFromPixelFormat(const TexPixelFormat &pixel_format)
    {
        if (pixel_format.channels == 0)
        {
            const auto format = GetTextureCompressionFormat(pixel_format);
            for (const auto &entry : compression_formats)
                if (entry.file_format == format)
                    return entry.vk_format;
            return VK_FORMAT_UNDEFINED;
        }

        return GetVulkanFormat(pixel_format);
    }

    bool MakeTexturePixelFormatFromVulkan(const VkFormat format, TexPixelFormat &out_pixel_format)
    {
        out_pixel_format = TexPixelFormat{};
        if (format == VK_FORMAT_UNDEFINED)
            return false;

        for (const auto &entry : compression_formats)
        {
            if (entry.vk_format != format)
                continue;

            return hgl::strcpy(out_pixel_format.compress_format, sizeof(out_pixel_format.compress_format),
                               GetTextureCompressionFormatName(entry.file_format)) > 0;
        }

        for (uint i = 0; i < VulkanTexturePixelFormatCount; ++i)
        {
            const VulkanTexturePixelFormat &entry = pf_list[i];
            if (entry.format != format)
                continue;

            out_pixel_format.channels = entry.channels;
            memcpy(out_pixel_format.colors, entry.colors, sizeof(entry.colors));
            memcpy(out_pixel_format.bits, entry.bits, sizeof(entry.bits));
            out_pixel_format.datatype = static_cast<uint8>(entry.type);
            return true;
        }

        return false;
    }

    bool DecodeTexture2DFromHeaderBytes(const TextureFileHeader &header,
                                        VkFormat &out_format,
                                        uint32 &out_mipmap_zero_bytes,
                                        uint32 &out_total_bytes)
    {
        out_format=VK_FORMAT_UNDEFINED;
        out_mipmap_zero_bytes=0;
        out_total_bytes=0;

        constexpr char TEXTURE_FILE_HEADER[]="Texture";
        constexpr uint TEXTURE_FILE_HEADER_LENGTH=sizeof(TEXTURE_FILE_HEADER)-1;

        if(memcmp(&header.id_str,TEXTURE_FILE_HEADER,TEXTURE_FILE_HEADER_LENGTH))
        {
            MLogErrorF(SceneTexture,"not a texture file.");
            return(false);
        }

        if(header.version!=0)
        {
            MLogError(SceneTexture, OS_TEXT("unknown texture file version: ") + OSString::numberOf(header.version));
            return(false);
        }

        const VkFormat format = GetTextureFormatFromPixelFormat(header.pixel_format);
        if(header.pixel_format.channels==0 && format==VK_FORMAT_UNDEFINED)
        {
            const OSString fmt_name = to_oschar((u8char *)header.pixel_format.compress_format,9);
            MLogError(SceneTexture, OS_TEXT("unknown texture compress format: ") + fmt_name);
            return(false);
        }

        const uint32 pixels_count = header.width*header.height;

        uint32 zero_bytes, total;

        if(header.pixel_format.channels==0)
            zero_bytes = ComputeTexture2DMipmapChainBytes(header.pixel_format, header.width, header.height, 0, 1);
        else
            zero_bytes = (pixels_count*header.pixel_format.pixel_bits())>>3;

        if(header.mipmaps<=1)
            total=zero_bytes;
        else
            total=ComputeTexture2DMipmapChainBytes(header.pixel_format,header.width,header.height,zero_bytes,header.mipmaps);

        out_format=format;
        out_mipmap_zero_bytes=zero_bytes;
        out_total_bytes=total;
        return(true);
    }

    bool DecodeTexture2DFromFileBytes(const void *bytes,
                                      int64 size,
                                      TextureFileHeader &out_header,
                                      VkFormat &out_format,
                                      uint32 &out_mipmap_zero_bytes,
                                      uint32 &out_total_bytes)
    {
        out_format=VK_FORMAT_UNDEFINED;
        out_mipmap_zero_bytes=0;
        out_total_bytes=0;

        if(!bytes||size<(int64)TextureFileHeaderLength)
            return(false);

        TextureFileHeader header;

        memcpy(&header,bytes,sizeof(TextureFileHeader));

        uint32 zero_bytes=0,total=0;

        if(!DecodeTexture2DFromHeaderBytes(header,out_format,zero_bytes,total))
            return(false);

        if(size<(int64)(TextureFileHeaderLength+(int64)total))
        {
            MLogErrorF(SceneTexture,"texture file data size error.");
            out_format=VK_FORMAT_UNDEFINED;
            out_mipmap_zero_bytes=0;
            out_total_bytes=0;
            return(false);
        }

        out_header=header;
        out_mipmap_zero_bytes=zero_bytes;
        out_total_bytes=total;

        return(true);
    }

    bool DecodeTextureCubeFromFileBytes(const void *bytes,
                                        int64 size,
                                        TextureFileHeader &out_header,
                                        VkFormat &out_format,
                                        uint32 &out_mipmap_zero_bytes,
                                        uint32 &out_total_bytes)
    {
        out_format=VK_FORMAT_UNDEFINED;
        out_mipmap_zero_bytes=0;
        out_total_bytes=0;

        if(!bytes||size<(int64)TextureFileHeaderLength)
            return(false);

        TextureFileHeader header;
        memcpy(&header,bytes,sizeof(TextureFileHeader));

        VkFormat format=VK_FORMAT_UNDEFINED;
        uint32 zero_bytes=0,total_face_bytes=0;
        if(!DecodeTexture2DFromHeaderBytes(header,format,zero_bytes,total_face_bytes))
            return(false);

        const uint64 total_bytes=static_cast<uint64>(total_face_bytes)*6u;
        if(total_bytes>0xFFFFFFFFull
           || size<(int64)(static_cast<uint64>(TextureFileHeaderLength)+total_bytes))
            return(false);

        out_header=header;
        out_format=format;
        out_mipmap_zero_bytes=zero_bytes;
        out_total_bytes=static_cast<uint32>(total_bytes);
        return(true);
    }

    bool TextureLoader::Load(io::InputStream *is)
    {
        if(!is)return(false);

        if(is->Read(&file_header,sizeof(TextureFileHeader))!=sizeof(TextureFileHeader))
            return(false);

        constexpr char TEXTURE_FILE_HEADER[]="Texture";
        constexpr uint TEXTURE_FILE_HEADER_LENGTH=sizeof(TEXTURE_FILE_HEADER)-1;

        if(memcmp(&file_header.id_str,TEXTURE_FILE_HEADER,TEXTURE_FILE_HEADER_LENGTH))
        {
            LogErrorF("not a texture file.");
            return(false);
        }

        if(file_header.version!=0)
        {
            LogError(OS_TEXT("unknown texture file version: ") + OSString::numberOf(file_header.version));
            return(false);
        }

//            if(file_header.type!=type)
//                return(false);

        const VkFormat resolved_format = GetTextureFormatFromPixelFormat(file_header.pixel_format);
        if(file_header.pixel_format.channels==0 && resolved_format==VK_FORMAT_UNDEFINED)
        {
            const OSString fmt_name = to_oschar((u8char *)file_header.pixel_format.compress_format,9);
            LogError(OS_TEXT("unknown texture compress format: ") + fmt_name);
            return(false);
        }
        format=resolved_format;

        //计算0级mipmap图像的字节数
        if(file_header.pixel_format.channels==0)
            mipmap_zero_total_bytes = ComputeTexture2DMipmapChainBytes(file_header.pixel_format, file_header.width, file_header.height, 0, 1);
        else
            mipmap_zero_total_bytes = (GetPixelsCount()*file_header.pixel_format.pixel_bits())>>3;

        total_bytes=GetTotalBytes();

        const uint32 file_left_bytes=is->Available();

        if(file_left_bytes<total_bytes)
        {
            LogErrorF("texture file data size error.");
            return(false);
        }

        void *ptr=OnBegin(total_bytes,format);

        if(!ptr)
        {
            LogErrorF("texture OnBegin() failed.");
            return(false);
        }

        if(is->Read(ptr,total_bytes)!=total_bytes)
            OnError();

        OnEnd();

        return(true);
    }

    bool TextureLoader::Load(const OSString &filename)
    {
        // 统一取流：`filename` 既可以是历史裸路径，也可以是 `pack(res):tex/xxx`
        // （无扩展名逻辑路径）或 `pack(res):id:<32 hex>`。
        AnsiString open_error;

        io::InputStream *is=OpenAssetInputStream(filename,asset::AssetType::Texture,&open_error);

        if(!is)
        {
            LogError(OS_TEXT("open texture file<")+filename+OS_TEXT("> failed: ")+ToOSString(open_error.c_str()));
            return(false);
        }

        const bool load_ok=this->Load(is);

        delete is;

        if(!load_ok)
        {
            LogError(OS_TEXT("load texture file<") + filename + OS_TEXT("> failed."));
            return(false);
        }

        LogVerbose(OS_TEXT("load texture file<") + filename + OS_TEXT("> successed!"));
        return(true);
    }
}//namespace hgl::scene
