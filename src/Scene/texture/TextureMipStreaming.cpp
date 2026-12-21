#include <hgl/scene/texture/TextureMipStreaming.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/render/vulkan/VK.h>
#include <cmath>

namespace hgl::scene
{
    namespace
    {
        bool Fail(TextureMipError *out, TextureMipError error)
        {
            if (out) *out = error;
            return false;
        }

        uint32 MaxMipCount(uint32 w, uint32 h)
        {
            uint32 m = 1;
            uint32 v = w > h ? w : h;
            while (v > 1u) { v >>= 1u; ++m; }
            return m;
        }

        uint32 DimensionAt(const uint32 v, uint32 level)
        {
            const uint32 r = v >> level;
            return r ? r : 1u;
        }

        bool IsBCFormat(VkFormat format)
        {
            return ::hgl::render::vulkan::IsBlockCompressedFormat(format) && format >= PF_BC1_RGBUN && format <= PF_BC7s;
        }

        uint32 BCBlockBytes(VkFormat format)
        {
            return (format == PF_BC1_RGBUN || format == PF_BC1_RGBs || format == PF_BC1_RGBAUN
                    || format == PF_BC1_RGBAs || format == PF_BC4UN || format == PF_BC4SN) ? 8u : 16u;
        }

        uint64 PrefixBytes(const TexPixelFormat &pf, uint32 w, uint32 h, uint32 count)
        {
            if (!count) return 0;
            const uint32 zero = pf.channels
                ? (uint32)(((uint64)w * h * pf.pixel_bits()) >> 3)
                : ComputeTexture2DMipmapChainBytes(pf, w, h, 0, 1);
            return ComputeTexture2DMipmapChainBytes(pf, w, h, zero, count);
        }
    }

    const char *GetTextureMipErrorName(TextureMipError error)
    {
        switch (error)
        {
            case TextureMipError::None: return "None";
            case TextureMipError::InvalidHeader: return "InvalidHeader";
            case TextureMipError::InvalidDimensions: return "InvalidDimensions";
            case TextureMipError::InvalidFormat: return "InvalidFormat";
            case TextureMipError::MissingRequiredMipChain: return "MissingRequiredMipChain";
            case TextureMipError::AllocationLevelUnsupported: return "AllocationLevelUnsupported";
            case TextureMipError::InvalidQualityLimit: return "InvalidQualityLimit";
            case TextureMipError::InvalidInitialTail: return "InvalidInitialTail";
            case TextureMipError::RangeOutOfBounds: return "RangeOutOfBounds";
            case TextureMipError::TruncatedSource: return "TruncatedSource";
            case TextureMipError::UnsupportedSourceRange: return "UnsupportedSourceRange";
            case TextureMipError::InvalidChunk: return "InvalidChunk";
            case TextureMipError::InvalidBudget: return "InvalidBudget";
            default: return "Unknown";
        }
    }

    AnsiString DescribeTextureMipError(TextureMipError error, const OSString &source)
    {
        AnsiString text = "TextureMipStreaming asset error: ";
        text += GetTextureMipErrorName(error);
        (void)source;
        return text;
    }

    bool ValidateTextureMipLayout(const TextureMipLayout &layout, uint64 file_size, TextureMipError *error)
    {
        if (error) *error = TextureMipError::None;
        if (!layout.source_width || !layout.source_height || !layout.source_mipmaps
            || (layout.faces != 1 && layout.faces != 6))
            return Fail(error, TextureMipError::InvalidDimensions);
        if (!::hgl::render::vulkan::CheckVulkanFormat(layout.format) || !layout.pixel_bits)
            return Fail(error, TextureMipError::InvalidFormat);
        const uint32 max_mips = MaxMipCount(layout.source_width, layout.source_height);
        if (layout.source_mipmaps != max_mips || layout.required_mipmaps != max_mips)
            return Fail(error, TextureMipError::MissingRequiredMipChain);
        if (layout.levels.GetCount() != (int)layout.source_mipmaps)
            return Fail(error, TextureMipError::MissingRequiredMipChain);

        uint64 expected_offset = TextureFileHeaderLength;
        uint64 total = 0;
        for (uint32 i = 0; i < layout.source_mipmaps; ++i)
        {
            const TextureMipLevel &level = layout.levels[i];
            const uint32 w = DimensionAt(layout.source_width, i);
            const uint32 h = DimensionAt(layout.source_height, i);
            if (level.width != w || level.height != h || !level.face_bytes
                || level.stored_bytes != level.face_bytes * layout.faces
                || level.file_offset != expected_offset)
                return Fail(error, TextureMipError::InvalidHeader);
            if (level.stored_bytes > UINT64_MAX - expected_offset)
                return Fail(error, TextureMipError::RangeOutOfBounds);
            expected_offset += level.stored_bytes;
            if (level.stored_bytes > UINT64_MAX - total)
                return Fail(error, TextureMipError::RangeOutOfBounds);
            total += level.stored_bytes;
        }
        if (total != layout.payload_bytes)
            return Fail(error, TextureMipError::InvalidHeader);
        if (file_size && (file_size < expected_offset || file_size - TextureFileHeaderLength < total))
            return Fail(error, TextureMipError::TruncatedSource);
        return true;
    }

    bool BuildTextureMipLayout(const TextureFileHeader &header, VkFormat format,
                               TextureMipLayout &out, TextureMipError *error)
    {
        out = TextureMipLayout{};
        if (error) *error = TextureMipError::None;
        if (!header.width || !header.height || !header.mipmaps)
            return Fail(error, TextureMipError::InvalidDimensions);
        if (!::hgl::render::vulkan::CheckVulkanFormat(format))
            return Fail(error, TextureMipError::InvalidFormat);
        const uint32 bits = header.pixel_format.pixel_bits();
        if (!bits)
            return Fail(error, TextureMipError::InvalidFormat);
        out.source_width = header.width;
        out.source_height = header.height;
        out.source_mipmaps = header.mipmaps;
        out.faces = 1;
        out.format = format;
        out.pixel_bits = bits;
        out.required_mipmaps = MaxMipCount(header.width, header.height);
        if (header.mipmaps != out.required_mipmaps)
            return Fail(error, TextureMipError::MissingRequiredMipChain);

        uint64 prior = 0;
        uint64 offset = TextureFileHeaderLength;
        for (uint32 i = 0; i < header.mipmaps; ++i)
        {
            const uint32 w = DimensionAt(header.width, i);
            const uint32 h = DimensionAt(header.height, i);
            const uint64 prefix = PrefixBytes(header.pixel_format, header.width, header.height, i + 1);
            if (prefix < prior)
                return Fail(error, TextureMipError::InvalidHeader);
            const uint64 face = prefix - prior;
            if (!face || face > UINT64_MAX / out.faces || offset > UINT64_MAX - face * out.faces)
                return Fail(error, TextureMipError::RangeOutOfBounds);
            prior = prefix;
            TextureMipLevel level;
            level.width = w;
            level.height = h;
            level.face_bytes = face;
            level.stored_bytes = face * out.faces;
            level.file_offset = offset;
            out.levels.Add(level);
            offset += level.stored_bytes;
        }
        if (offset < TextureFileHeaderLength)
            return Fail(error, TextureMipError::RangeOutOfBounds);
        out.payload_bytes = offset - TextureFileHeaderLength;
        return ValidateTextureMipLayout(out, 0, error);
    }

    bool PlanTextureMipAllocation(const TextureMipLayout &layout, uint32 max_dimension,
                                  uint32 initial_mip_limit, uint32 layers,
                                  TextureMipPlan &out, TextureMipError *error)
    {
        out = TextureMipPlan{};
        if (error) *error = TextureMipError::None;
        if (!ValidateTextureMipLayout(layout, 0, error))
            return false;
        if (!layers || layout.faces == 6 && layers != 1)
            return Fail(error, TextureMipError::InvalidDimensions);
        if (!max_dimension || !initial_mip_limit)
            return Fail(error, TextureMipError::InvalidQualityLimit);

        uint32 base = layout.source_mipmaps;
        for (uint32 i = 0; i < layout.source_mipmaps; ++i)
        {
            const TextureMipLevel &level = layout.levels[i];
            if (level.width <= max_dimension && level.height <= max_dimension)
            {
                base = i;
                break;
            }
        }
        if (base >= layout.source_mipmaps)
            return Fail(error, TextureMipError::AllocationLevelUnsupported);

        const uint32 target_w = layout.levels[base].width;
        const uint32 target_h = layout.levels[base].height;
        const uint32 target_mips = layout.source_mipmaps - base;
        if (target_mips != MaxMipCount(target_w, target_h))
            return Fail(error, TextureMipError::MissingRequiredMipChain);

        uint32 tail = base;
        while (tail < layout.source_mipmaps
               && (layout.levels[tail].width > initial_mip_limit
                   || layout.levels[tail].height > initial_mip_limit))
            ++tail;
        if (tail >= layout.source_mipmaps)
            return Fail(error, TextureMipError::InvalidInitialTail);

        uint64 alloc = 0;
        uint64 initial = 0;
        if (layers > UINT64_MAX / layout.faces)
            return Fail(error, TextureMipError::RangeOutOfBounds);
        const uint64 chain_multiplier = (uint64)layers * layout.faces;
        for (uint32 i = base; i < layout.source_mipmaps; ++i)
        {
            const uint64 size = layout.levels[i].face_bytes;
            if (size > UINT64_MAX / chain_multiplier || alloc > UINT64_MAX - size * chain_multiplier)
                return Fail(error, TextureMipError::RangeOutOfBounds);
            alloc += size * chain_multiplier;
            if (i >= tail)
            {
                if (size > UINT64_MAX / chain_multiplier || initial > UINT64_MAX - size * chain_multiplier)
                    return Fail(error, TextureMipError::RangeOutOfBounds);
                initial += size * chain_multiplier;
            }
        }
        out.allocated_width = target_w;
        out.allocated_height = target_h;
        out.allocated_mipmaps = target_mips;
        out.base_source_mip = base;
        out.initial_tail_mip = tail - base;
        out.allocated_bytes = alloc;
        out.initial_payload_bytes = initial;
        return true;
    }

    bool PlanTextureMipChunk(const TextureMipLayout &layout, const TextureMipPlan &plan,
                             uint32 target_mip, uint32 start_y, uint32 max_y, uint32 max_bytes,
                             TextureMipChunk &out, TextureMipError *error, uint32 face)
    {
        out = TextureMipChunk{};
        if (error) *error = TextureMipError::None;
        if (plan.base_source_mip + target_mip >= (uint32)layout.levels.GetCount()
            || target_mip >= plan.allocated_mipmaps)
            return Fail(error, TextureMipError::RangeOutOfBounds);
        if (!max_y || !max_bytes)
            return Fail(error, TextureMipError::InvalidBudget);
        const TextureMipLevel &src = layout.levels[plan.base_source_mip + target_mip];
        if (start_y >= src.height)
            return Fail(error, TextureMipError::InvalidChunk);
        const uint32 rows_end = src.height < max_y ? src.height : max_y;
        if (rows_end <= start_y)
            return Fail(error, TextureMipError::InvalidChunk);

        if ((layout.faces == 6 && face >= 6) || (layout.faces != 1 && layout.faces != 6))
            return Fail(error, TextureMipError::InvalidChunk);
        // Cube 是 mip-major 六面连续；分块任务一次只读一个面，target layer 即 face。
        if (layout.faces == 6 && max_y > src.height)
            return Fail(error, TextureMipError::InvalidChunk);

        if (IsBCFormat(layout.format))
        {
            const uint32 blocks_x = (src.width + 3u) / 4u;
            const uint32 blocks_y = (src.height + 3u) / 4u;
            const uint32 block_bytes = BCBlockBytes(layout.format);
            if (src.face_bytes != (uint64)blocks_x * blocks_y * block_bytes)
                return Fail(error, TextureMipError::InvalidFormat);
            if ((start_y & 3u) != 0u)
                return Fail(error, TextureMipError::InvalidChunk);
            const uint32 block_start = start_y / 4u;
            if (block_start >= blocks_y)
                return Fail(error, TextureMipError::InvalidChunk);
            const uint32 pixel_end = src.height < max_y ? src.height : max_y;
            const uint32 block_limit = (pixel_end + 3u) / 4u < blocks_y
                ? (pixel_end + 3u) / 4u : blocks_y;
            if (block_limit <= block_start)
                return Fail(error, TextureMipError::InvalidChunk);
            const uint32 row_bytes = blocks_x * block_bytes;
            if (!row_bytes)
                return Fail(error, TextureMipError::InvalidFormat);
            const uint32 budget_blocks = max_bytes / row_bytes;
            if (!budget_blocks)
                return Fail(error, TextureMipError::InvalidBudget);
            uint32 block_count = block_limit - block_start;
            if (block_count > budget_blocks)
                block_count = budget_blocks;
            const uint64 packed = (uint64)row_bytes * block_count;
            if (!packed || packed > max_bytes)
                return Fail(error, TextureMipError::InvalidBudget);
            const uint64 remaining_pixels = (uint64)src.height - start_y;
            const uint64 covered_pixels = (uint64)block_count * 4u;
            const uint32 rows = (uint32)(covered_pixels < remaining_pixels ? covered_pixels : remaining_pixels);
            out.target_mip = target_mip;
            out.target_width = src.width;
            out.target_height = src.height;
            out.face = layout.faces == 6 ? face : 0;
            out.y = start_y;
            out.width = src.width;
            out.height = rows;
            out.source_offset = src.file_offset
                + (layout.faces == 6 ? (uint64)face * src.face_bytes : 0)
                + (uint64)row_bytes * block_start;
            out.payload_bytes = packed;
            return true;
        }

        const uint64 straight = ((uint64)src.width * layout.pixel_bits) >> 3;
        uint32 row_bytes = 0;
        if (src.face_bytes == straight * src.height)
            row_bytes = (uint32)straight;
        else if (src.face_bytes % src.height == 0)
            row_bytes = (uint32)(src.face_bytes / src.height);
        else
            return Fail(error, TextureMipError::InvalidChunk);
        if (!row_bytes)
            return Fail(error, TextureMipError::InvalidChunk);
        if (src.height == 1 && start_y != 0)
            return Fail(error, TextureMipError::InvalidChunk);
        const uint32 available_rows = rows_end - start_y;
        const uint32 budget_rows = max_bytes / row_bytes;
        if (!budget_rows)
            return Fail(error, TextureMipError::InvalidBudget);
        const uint32 rows = available_rows < budget_rows ? available_rows : budget_rows;
        const uint64 packed = (uint64)row_bytes * rows;
        if (!packed || packed > max_bytes)
            return Fail(error, TextureMipError::InvalidBudget);
        out.target_mip = target_mip;
        out.target_width = src.width;
        out.target_height = src.height;
        out.face = layout.faces == 6 ? face : 0;
        out.y = start_y;
        out.width = src.width;
        out.height = rows;
        out.source_offset = src.file_offset
            + (layout.faces == 6 ? (uint64)face * src.face_bytes : 0)
            + (uint64)row_bytes * start_y;
        out.payload_bytes = packed;
        return true;
    }

    uint32 EstimateTextureDemandDimension(float world_size, float distance_to_camera,
                                         float vertical_fov_radians, uint32 viewport_height,
                                         float texels_per_screen_pixel, uint32 allocated_max_dimension)
    {
        if (!allocated_max_dimension || world_size <= 0.0f || distance_to_camera <= 0.0f
            || vertical_fov_radians <= 0.0f || viewport_height == 0 || texels_per_screen_pixel <= 0.0f)
            return allocated_max_dimension;
        const float projected = (world_size / distance_to_camera)
            * (float)viewport_height / (2.0f * std::tan(vertical_fov_radians * 0.5f));
        const float wanted = projected * texels_per_screen_pixel;
        uint32 dim = 1;
        while (dim < allocated_max_dimension && (float)dim < wanted && dim <= 0x40000000u)
            dim <<= 1;
        return dim < allocated_max_dimension ? dim : allocated_max_dimension;
    }
}