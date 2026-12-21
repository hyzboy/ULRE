#include <hgl/scene/vulkan/assets/TextureArrayLayout.h>

#include <hgl/render/vulkan/Format.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene
{
    namespace
    {
        bool Add64(const uint64 a, const uint64 b, uint64 &out)
        {
            if (a > ~static_cast<uint64>(0) - b)
                return false;
            out = a + b;
            return true;
        }

        bool Mul64(const uint64 a, const uint64 b, uint64 &out)
        {
            if (a != 0 && b > ~static_cast<uint64>(0) / a)
                return false;
            out = a * b;
            return true;
        }

        bool FailLayout(AnsiString *error, const char *text)
        {
            if (error)
                *error = AnsiString(text);
            return false;
        }
    }

    bool ParseTexturePixelFormatName(const AnsiString &name, TexPixelFormat &out_pixel_format)
    {
        out_pixel_format = TexPixelFormat{};
        if (name.IsEmpty())
            return false;

        const ::hgl::render::vulkan::Format *vf = ::hgl::render::vulkan::GetVulkanFormat(name.c_str());
        if (!vf)
            return false;

        return MakeTexturePixelFormatFromVulkan(vf->format, out_pixel_format);
    }

    const char *GetTexturePixelFormatName(const TexPixelFormat &pixel_format)
    {
        const VkFormat format = GetTextureFormatFromPixelFormat(pixel_format);
        return ::hgl::render::vulkan::GetVulkanFormatName(format);
    }

    bool MakeTextureArrayLayout(const TextureArraySpec &spec,
                                TextureArrayLayout &out_layout,
                                AnsiString *out_error)
    {
        out_layout = TextureArrayLayout{};
        if (spec.schema != kTextureArraySpecSchema)
            return FailLayout(out_error, "数组契约必须是模式 2");
        if (spec.width == 0 || spec.height == 0 || spec.width > 16384 || spec.height > 16384)
            return FailLayout(out_error, "数组尺寸必须在 1..16384");
        if (spec.mipmaps < 1)
            return FailLayout(out_error, "数组必须声明具体 mip 级数");
        if (!ParseTexturePixelFormatName(spec.format, out_layout.pixel_format))
            return FailLayout(out_error, "无法识别的像素格式名");
        out_layout.format = GetTextureFormatFromPixelFormat(out_layout.pixel_format);
        if (out_layout.format == VK_FORMAT_UNDEFINED)
            return FailLayout(out_error, "像素格式名未映射到有效纹理格式");

        if (spec.mip_policy == "source")
            out_layout.policy = TextureArrayMipPolicy::Source;
        else if (spec.mip_policy == "generate")
            out_layout.policy = TextureArrayMipPolicy::Generate;
        else
            return FailLayout(out_error, "mip_policy 必须是 source 或 generate");

        uint32 max_dim = spec.width > spec.height ? spec.width : spec.height;
        uint32 max_mips = 1;
        while (max_dim > 1) { max_dim >>= 1; ++max_mips; }
        if (spec.mipmaps > max_mips)
            return FailLayout(out_error, "mip 级数超过尺寸允许的最大值");

        out_layout.width = spec.width;
        out_layout.height = spec.height;
        out_layout.mipmaps = spec.mipmaps;
        return true;
    }

    const char *GetTextureArrayMipPolicyName(const TextureArrayMipPolicy policy)
    {
        return policy == TextureArrayMipPolicy::Generate ? "generate" : "source";
    }

    const char *GetTextureArrayLayerErrorName(const TextureArrayLayerError error)
    {
        switch (error)
        {
            case TextureArrayLayerError::None: return "ok";
            case TextureArrayLayerError::InvalidContract: return "invalid_contract";
            case TextureArrayLayerError::SizeMismatch: return "size_mismatch";
            case TextureArrayLayerError::FormatMismatch: return "format_mismatch";
            case TextureArrayLayerError::SourceMipsInvalid: return "source_mips_invalid";
            case TextureArrayLayerError::SourceMipsInsufficient: return "source_mips_insufficient";
            case TextureArrayLayerError::CompressedGenerationUnsupported: return "compressed_generation_unsupported";
            case TextureArrayLayerError::DeviceCapabilityMissing: return "device_capability_missing";
            default: return "unknown";
        }
    }

    bool ComputeTextureArrayLayerBytes(const TextureArrayLayout &layout,
                                       uint64 &out_bytes,
                                       AnsiString *out_error)
    {
        out_bytes = 0;
        if (layout.width == 0 || layout.height == 0 || layout.mipmaps == 0
            || layout.pixel_format.channels == 0 && layout.pixel_format.compress_format[0] == 0)
            return FailLayout(out_error, "无效的数组布局");

        const bool compressed = layout.pixel_format.channels == 0;
        const uint32 bits = layout.pixel_format.pixel_bits();
        if (bits == 0)
            return FailLayout(out_error, "无效的像素位宽");

        uint32 width = layout.width;
        uint32 height = layout.height;
        uint64 total = 0;

        for (uint32 level = 0; level < layout.mipmaps; ++level)
        {
            uint64 level_bytes = 0;
            if (compressed)
            {
                const uint64 block_bytes = bits <= 4 ? 8 : 16;
                const uint64 blocks_x = (static_cast<uint64>(width) + 3) / 4;
                const uint64 blocks_y = (static_cast<uint64>(height) + 3) / 4;
                if (!Mul64(blocks_x, blocks_y, level_bytes)
                    || !Mul64(level_bytes, block_bytes, level_bytes))
                    return FailLayout(out_error, "压缩 mip 字节数溢出");
            }
            else
            {
                if (!Mul64(width, height, level_bytes)
                    || !Mul64(level_bytes, bits, level_bytes)
                    || level_bytes % 8 != 0)
                    return FailLayout(out_error, "非压缩 mip 字节数溢出或非整字节");
                level_bytes /= 8;
            }

            if (!Add64(total, level_bytes, total))
                return FailLayout(out_error, "mip 链总字节数溢出");

            if (width > 1) width >>= 1;
            if (height > 1) height >>= 1;
        }

        out_bytes = total;
        return true;
    }

    bool PlanTextureArrayLayer(const TextureArrayLayout &layout,
                               const uint32 source_width,
                               const uint32 source_height,
                               const VkFormat source_format,
                               const uint32 source_mipmaps,
                               const bool device_can_generate,
                               TextureArrayLayerPlan *out_plan,
                               TextureArrayLayerError *out_error)
    {
        if (out_plan)
            *out_plan = TextureArrayLayerPlan{};
        if (out_error)
            *out_error = TextureArrayLayerError::None;

        if (layout.width == 0 || layout.height == 0 || layout.mipmaps == 0
            || layout.format == VK_FORMAT_UNDEFINED)
        {
            if (out_error) *out_error = TextureArrayLayerError::InvalidContract;
            return false;
        }
        if (source_width != layout.width || source_height != layout.height)
        {
            if (out_error) *out_error = TextureArrayLayerError::SizeMismatch;
            return false;
        }
        if (source_format != layout.format)
        {
            if (out_error) *out_error = TextureArrayLayerError::FormatMismatch;
            return false;
        }
        if (source_mipmaps < 1)
        {
            if (out_error) *out_error = TextureArrayLayerError::SourceMipsInvalid;
            return false;
        }

        TextureArrayLayerPlan plan;
        if (source_mipmaps >= layout.mipmaps)
        {
            plan.mode = TextureArrayLayerMode::CopySourceMips;
            plan.copy_mips = layout.mipmaps;
        }
        else if (layout.policy == TextureArrayMipPolicy::Generate
                 && source_mipmaps == 1
                 && !::hgl::render::vulkan::IsBlockCompressedFormat(layout.format))
        {
            if (!device_can_generate)
            {
                if (out_error) *out_error = TextureArrayLayerError::DeviceCapabilityMissing;
                return false;
            }
            plan.mode = TextureArrayLayerMode::CopyBaseThenGenerate;
            plan.copy_mips = 1;
            plan.generate_mips = layout.mipmaps - 1;
        }
        else if (layout.policy == TextureArrayMipPolicy::Generate
                 && source_mipmaps == 1
                 && ::hgl::render::vulkan::IsBlockCompressedFormat(layout.format))
        {
            if (out_error) *out_error = TextureArrayLayerError::CompressedGenerationUnsupported;
            return false;
        }
        else
        {
            if (out_error) *out_error = TextureArrayLayerError::SourceMipsInsufficient;
            return false;
        }

        if (!ComputeTextureArrayLayerBytes(layout, plan.logical_bytes))
        {
            if (out_error) *out_error = TextureArrayLayerError::InvalidContract;
            return false;
        }

        if (out_plan)
            *out_plan = plan;
        return true;
    }

    bool ComputeTextureArrayBudget(const TextureArrayLayout &layout,
                                   const uint64 *source_file_bytes,
                                   const uint64 *staging_bytes,
                                   const int layer_count,
                                   const int max_inflight_layers,
                                   const uint64 staging_alignment,
                                   TextureArrayByteBudget &out_budget,
                                   AnsiString *out_error)
    {
        out_budget = TextureArrayByteBudget{};
        if (layer_count <= 0 || layer_count > kTextureArrayMaxLayers
            || !source_file_bytes || !staging_bytes || max_inflight_layers < 0)
            return FailLayout(out_error, "预算输入非法");

        uint64 per_layer = 0;
        if (!ComputeTextureArrayLayerBytes(layout, per_layer))
        {
            if (out_error) *out_error = AnsiString("数组布局非法");
            return false;
        }
        if (!Mul64(per_layer, static_cast<uint64>(layer_count), out_budget.logical_bytes))
            return FailLayout(out_error, "逻辑纹理字节溢出");

        const uint64 alignment = staging_alignment ? staging_alignment : 1;
        ValueArray<uint64> aligned;
        aligned.Reserve(layer_count);

        for (int i = 0; i < layer_count; ++i)
        {
            uint64 io = 0, upload = 0;
            if (!Add64(out_budget.io_bytes, source_file_bytes[i], io)
                || !Add64(out_budget.upload_bytes, staging_bytes[i], upload))
                return FailLayout(out_error, "IO/上传字节溢出");
            out_budget.io_bytes = io;
            out_budget.upload_bytes = upload;

            const uint64 size = staging_bytes[i];
            uint64 rounded = 0;
            if (size > ~static_cast<uint64>(0) - (alignment - 1))
                return FailLayout(out_error, "staging 对齐溢出");
            rounded = (size + alignment - 1) / alignment * alignment;
            aligned.Add(rounded);
            if (aligned.GetCount() != i + 1)
                return FailLayout(out_error, "staging 列表分配失败");
        }

        for (int i = 1; i < aligned.GetCount(); ++i)
        {
            const uint64 value = aligned[i];
            int j = i - 1;
            while (j >= 0 && aligned[j] < value)
            {
                aligned[j + 1] = aligned[j];
                --j;
            }
            aligned[j + 1] = value;
        }

        int take = max_inflight_layers;
        if (take > layer_count)
            take = layer_count;
        for (int i = 0; i < take; ++i)
        {
            if (!Add64(out_budget.staging_peak_bytes, aligned[i], out_budget.staging_peak_bytes))
                return FailLayout(out_error, "staging 峰值溢出");
        }

        return true;
    }
}
