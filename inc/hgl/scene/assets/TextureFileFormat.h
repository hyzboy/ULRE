#pragma once

#include <hgl/CoreType.h>

namespace hgl::scene
{
    #pragma pack(push,1)
    struct TexPixelFormat
    {
        uint8 channels;                 // 0: block compression; 1–4: uncompressed

        union
        {
            struct
            {
                char    colors[4];
                uint8   bits[4];
                uint8   datatype;
            };

            struct
            {
                char compress_format[9];
            };
        };

        const uint pixel_bits() const;
    };

    constexpr uint TexPixelFormatLength = sizeof(TexPixelFormat);

    struct alignas(8) TextureFileHeader
    {
        uint8 id_str[7];                ///<Texture\x1A
        uint8 version;                  ///<必须为0
        uint8 type;                     ///<贴图类型，等同于VkImageViewType

        union
        {
            uint32 length;              ///<长(1D纹理用)
            uint32 width;               ///<宽(2D/3D/Cube纹理用)
        };

        uint32 height;                  ///<高(2D/3D/Cube纹理用)

        union
        {
            uint32 depth;               ///<深度(3D纹理用)
            uint32 layers;              ///<层数(Arrays纹理用)
        };

        TexPixelFormat pixel_format;    ///<象素格式
        uint8 mipmaps;                  ///<mipmaps
    };
    #pragma pack(pop)

    constexpr uint TextureFileHeaderLength = sizeof(TextureFileHeader);
    static_assert(TexPixelFormatLength == 10);
    static_assert(TextureFileHeaderLength == 32);

    enum class TextureCompressionFormat : uint8
    {
        Unknown,
        BC1RGB,
        BC1RGBA,
        BC2,
        BC3,
        BC4,
        BC5,
        BC6H,
        BC6H_SF,
        BC7,
    };

    TextureCompressionFormat GetTextureCompressionFormat(const TexPixelFormat &pixel_format);
    const char *GetTextureCompressionFormatName(TextureCompressionFormat format);

    const uint32 ComputeMipmapBytes1D(uint32 length,uint32 bytes,uint mip_level);
    const uint32 ComputeMipmapBytes2D(uint32 width,uint32 height,uint32 bytes,uint mip_level);
    const uint32 ComputeMipmapBytes3D(uint32 width,uint32 height,uint32 depth,uint32 bytes,uint mip_level);
    const uint32 ComputeTexture2DMipmapChainBytes(const TexPixelFormat &pixel_format,uint32 width,uint32 height,uint32 mipmap_zero_bytes,uint mip_level);
}
