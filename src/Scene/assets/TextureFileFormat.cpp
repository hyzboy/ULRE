#include <hgl/scene/assets/TextureFileFormat.h>
#include <hgl/type/Str.Comp.h>
#include <hgl/type/Str.Length.h>

namespace hgl::scene
{
    namespace
    {
        struct CompressionFormatInfo
        {
            TextureCompressionFormat format;
            const char *name;
            uint bits;
        };

        constexpr CompressionFormatInfo compression_formats[] =
        {
            {TextureCompressionFormat::BC1RGB,  "BC1RGB",   4},
            {TextureCompressionFormat::BC1RGBA, "BC1RGBA",  4},
            {TextureCompressionFormat::BC2,    "BC2",      8},
            {TextureCompressionFormat::BC3,    "BC3",      8},
            {TextureCompressionFormat::BC4,    "BC4",      4},
            {TextureCompressionFormat::BC5,    "BC5",      8},
            {TextureCompressionFormat::BC6H,   "BC6H",     8},
            {TextureCompressionFormat::BC6H_SF,"BC6H_SF",  8},
            {TextureCompressionFormat::BC7,    "BC7",      8},
        };

        const CompressionFormatInfo *FindCompressionFormat(const TexPixelFormat &pixel_format)
        {
            const char *name = pixel_format.compress_format;
            const int len = hgl::strlen(name, sizeof(pixel_format.compress_format));
            if (len == 0 || len > 7)
                return nullptr;

            // Preserve the texture reader's first-match prefix order.
            for (const auto &info : compression_formats)
                if (hgl::strcmp(name, info.name, len) == 0)
                    return &info;

            return nullptr;
        }

        constexpr uint32 ComputeBCBlockBytes(const uint32 bits_per_pixel)
        {
            return bits_per_pixel <= 4 ? 8u : 16u;
        }

        constexpr uint32 ComputeBCLevelBytes2D(const uint32 width,const uint32 height,const uint32 bits_per_pixel)
        {
            const uint32 block_bytes = ComputeBCBlockBytes(bits_per_pixel);
            const uint32 blocks_x = (width  + 3u) / 4u;
            const uint32 blocks_y = (height + 3u) / 4u;
            return blocks_x * blocks_y * block_bytes;
        }
    }

    TextureCompressionFormat GetTextureCompressionFormat(const TexPixelFormat &pixel_format)
    {
        if (pixel_format.channels != 0)
            return TextureCompressionFormat::Unknown;

        const auto *info = FindCompressionFormat(pixel_format);
        return info ? info->format : TextureCompressionFormat::Unknown;
    }

    const char *GetTextureCompressionFormatName(const TextureCompressionFormat format)
    {
        for (const auto &info : compression_formats)
            if (info.format == format)
                return info.name;

        return nullptr;
    }

    const uint TexPixelFormat::pixel_bits() const
    {
        if (channels)
            return bits[0]+bits[1]+bits[2]+bits[3];

        const auto *info = FindCompressionFormat(*this);
        return info ? info->bits : 0;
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
            uint32 total = 0;
            const uint32 bits = pixel_format.pixel_bits();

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
}
