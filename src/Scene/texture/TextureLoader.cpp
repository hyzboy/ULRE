#include<hgl/log/LogModules.h>
#include<hgl/scene/texture/TextureLoader.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/utf.h>

namespace hgl::scene
{
    namespace
    {
        constexpr VkFormat CompressFormatList[]=
        {
            PF_BC1_RGBUN,
            PF_BC1_RGBAUN,
            PF_BC2UN,
            PF_BC3UN,
            PF_BC4UN,
            PF_BC5UN,
            PF_BC6UF,
            PF_BC6SF,
            PF_BC7UN
        };

        constexpr char CompressFormatNameList[][9]=
        {
            "BC1RGB",
            "BC1RGBA",
            "BC2",
            "BC3",
            "BC4",
            "BC5",
            "BC6H",
            "BC6H_SF",
            "BC7"
        };

        constexpr uint32 CompressFormatBits[]={4,4,8,8,4,8,8,8,8};

        constexpr uint32 CompressFormatCount=sizeof(CompressFormatList)/sizeof(VkFormat);

        constexpr uint32_t ComputeBCBlockBytes(const uint32_t bits_per_pixel)
        {
            return bits_per_pixel <= 4 ? 8u : 16u;
        }

        constexpr uint32_t ComputeBCLevelBytes2D(const uint32_t width,const uint32_t height,const uint32_t bits_per_pixel)
        {
            const uint32_t block_bytes = ComputeBCBlockBytes(bits_per_pixel);
            const uint32_t blocks_x = (width  + 3u) / 4u;
            const uint32_t blocks_y = (height + 3u) / 4u;
            return blocks_x * blocks_y * block_bytes;
        }

        const int GetCompressFormat(const char *name)
        {
            const size_t len =hgl::strlen(name);

            if(len == 0 || len > 7)   //目前没有名字超过7个字符的压缩格式
                return -1;

            for(uint i=0;i<CompressFormatCount;i++)
            {
                if(!memcmp(name,CompressFormatNameList[i],len))
                    return i;
            }

            return -1;
        }
    }

    const uint TexPixelFormat::pixel_bits()const
    {
        if(channels)
            return bits[0]+bits[1]+bits[2]+bits[3];

        int cf = GetCompressFormat(compress_format);

        if(cf>=0&&cf<CompressFormatCount)
            return CompressFormatBits[cf];

        return 0;
    }

    const uint32 ComputeMipmapBytes1D(uint32 length,uint32 bytes,uint mip_level)
    {
        uint32 total=0;

        while(length>=1&&mip_level>0)
        {
            --mip_level;

            if(bytes<8)
                total+=8;
            else
                total+=bytes;

            if(length==1)break;

            if(length>1){length>>=1;bytes>>=1;}
        }

        return total;
    }

    const uint32 ComputeMipmapBytes2D(uint32 width,uint32 height,uint32 bytes,uint mip_level)
    {
        uint32 total=0;

        while(width>=1&&height>=1&&mip_level>0)
        {
            --mip_level;

            if(bytes<8)
                total+=8;
            else
                total+=bytes;

            if(width==1&&height==1)break;

            if(width >1){width >>=1;bytes>>=1;}
            if(height>1){height>>=1;bytes>>=1;}
        }

        return total;
    }

    const uint32 ComputeMipmapBytes3D(uint32 width,uint32 height,uint32 depth,uint32 bytes,uint mip_level)
    {
        uint32 total=0;

        while(width>=1&&height>=1&&depth>=1&&mip_level>0)
        {
            --mip_level;

            if(bytes<8)
                total+=8;
            else
                total+=bytes;

            if(width==1&&height==1&&depth==1)break;

            if(depth >1){depth >>=1;bytes>>=1;}
            if(width >1){width >>=1;bytes>>=1;}
            if(height>1){height>>=1;bytes>>=1;}
        }

        return total;
    }

    const uint32 ComputeTexture2DMipmapChainBytes(const TexPixelFormat &pixel_format,
                                                  uint32 width,
                                                  uint32 height,
                                                  uint32 mipmap_zero_bytes,
                                                  uint mip_level)
    {
        if(mip_level == 0)
            return 0;

        if(pixel_format.channels == 0)
        {
            uint32_t total = 0;
            const uint32_t bits = pixel_format.pixel_bits();

            while(width >= 1 && height >= 1 && mip_level > 0)
            {
                --mip_level;
                total += ComputeBCLevelBytes2D(width, height, bits);

                if(width == 1 && height == 1)
                    break;

                if(width  > 1) width  >>= 1;
                if(height > 1) height >>= 1;
            }

            return total;
        }

        return ComputeMipmapBytes2D(width, height, mipmap_zero_bytes, mip_level);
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
            const int cf = GetCompressFormat(pixel_format.compress_format);
            if (cf >= 0 && cf < static_cast<int>(CompressFormatCount))
                return CompressFormatList[cf];
            return VK_FORMAT_UNDEFINED;
        }

        return GetVulkanFormat(pixel_format);
    }

    bool MakeTexturePixelFormatFromVulkan(const VkFormat format, TexPixelFormat &out_pixel_format)
    {
        out_pixel_format = TexPixelFormat{};
        if (format == VK_FORMAT_UNDEFINED)
            return false;

        for (uint i = 0; i < CompressFormatCount; ++i)
        {
            if (CompressFormatList[i] != format)
                continue;

            out_pixel_format.channels = 0;
            memcpy(out_pixel_format.compress_format, CompressFormatNameList[i],
                   strlen(CompressFormatNameList[i]) + 1);
            return true;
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

        VkFormat format;

        if(header.pixel_format.channels==0)
        {
            int cf = GetCompressFormat(header.pixel_format.compress_format);

            if(cf >= 0 && cf < CompressFormatCount)
                format=CompressFormatList[cf];
            else
            {
                const OSString fmt_name = to_oschar((u8char *)header.pixel_format.compress_format,9);

                MLogError(SceneTexture, OS_TEXT("unknown texture compress format: ") + fmt_name);
                return(false);
            }
        }
        else
        {
            format=GetVulkanFormat(header.pixel_format);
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

        if(file_header.pixel_format.channels==0)
        {
            int cf = GetCompressFormat(file_header.pixel_format.compress_format);

            if(cf >= 0 && cf < CompressFormatCount)
                format=CompressFormatList[cf];
            else
            {
                const OSString fmt_name = to_oschar((u8char *)file_header.pixel_format.compress_format,9);

                LogError(OS_TEXT("unknown texture compress format: ") + fmt_name);
                return(false);
            }
        }
        else
        {
            format=GetVulkanFormat(file_header.pixel_format);
        }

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
