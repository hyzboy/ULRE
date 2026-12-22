#include <hgl/scene/vulkan/SamplerPresetMaterializer.h>

namespace hgl::scene::vulkan
{
    namespace
    {
        bool ToVkFilter(const ::hgl::mtl::SamplerFilter value, VkFilter &out) noexcept
        {
            switch (value)
            {
                case ::hgl::mtl::SamplerFilter::Nearest:
                    out = VK_FILTER_NEAREST;
                    return true;
                case ::hgl::mtl::SamplerFilter::Linear:
                    out = VK_FILTER_LINEAR;
                    return true;
                default:
                    return false;
            }
        }

        bool ToVkMipmapMode(const ::hgl::mtl::SamplerMipmapMode value,
                            VkSamplerMipmapMode &out) noexcept
        {
            switch (value)
            {
                case ::hgl::mtl::SamplerMipmapMode::Nearest:
                    out = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                    return true;
                case ::hgl::mtl::SamplerMipmapMode::Linear:
                    out = VK_SAMPLER_MIPMAP_MODE_LINEAR;
                    return true;
                default:
                    return false;
            }
        }

        bool ToVkAddressMode(const ::hgl::mtl::SamplerAddressMode value,
                             VkSamplerAddressMode &out) noexcept
        {
            switch (value)
            {
                case ::hgl::mtl::SamplerAddressMode::Repeat:
                    out = VK_SAMPLER_ADDRESS_MODE_REPEAT;
                    return true;
                case ::hgl::mtl::SamplerAddressMode::MirroredRepeat:
                    out = VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
                    return true;
                case ::hgl::mtl::SamplerAddressMode::ClampToEdge:
                    out = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                    return true;
                case ::hgl::mtl::SamplerAddressMode::ClampToBorder:
                    out = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                    return true;
                case ::hgl::mtl::SamplerAddressMode::MirrorClampToEdge:
                    out = VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE;
                    return true;
                default:
                    return false;
            }
        }

        bool ToVkCompareOp(const ::hgl::mtl::MaterialCompareOp value,
                           VkCompareOp &out) noexcept
        {
            switch (value)
            {
                case ::hgl::mtl::MaterialCompareOp::Never:
                    out = VK_COMPARE_OP_NEVER;
                    return true;
                case ::hgl::mtl::MaterialCompareOp::Less:
                    out = VK_COMPARE_OP_LESS;
                    return true;
                case ::hgl::mtl::MaterialCompareOp::Equal:
                    out = VK_COMPARE_OP_EQUAL;
                    return true;
                case ::hgl::mtl::MaterialCompareOp::LessOrEqual:
                    out = VK_COMPARE_OP_LESS_OR_EQUAL;
                    return true;
                case ::hgl::mtl::MaterialCompareOp::Greater:
                    out = VK_COMPARE_OP_GREATER;
                    return true;
                case ::hgl::mtl::MaterialCompareOp::NotEqual:
                    out = VK_COMPARE_OP_NOT_EQUAL;
                    return true;
                case ::hgl::mtl::MaterialCompareOp::GreaterOrEqual:
                    out = VK_COMPARE_OP_GREATER_OR_EQUAL;
                    return true;
                case ::hgl::mtl::MaterialCompareOp::Always:
                    out = VK_COMPARE_OP_ALWAYS;
                    return true;
                default:
                    return false;
            }
        }
    }

    bool BuildSamplerPresetCreateInfo(const ::hgl::mtl::SamplerPresetValue &preset,
                                      VkSamplerCreateInfo &out) noexcept
    {
        VkSamplerCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        info.pNext = nullptr;
        info.flags = 0;
        if (!ToVkFilter(preset.mag_filter, info.magFilter)
         || !ToVkFilter(preset.min_filter, info.minFilter)
         || !ToVkMipmapMode(preset.mipmap_mode, info.mipmapMode)
         || !ToVkAddressMode(preset.address_mode, info.addressModeU)
         || !ToVkCompareOp(preset.compare_op, info.compareOp))
            return false;

        info.addressModeV = info.addressModeU;
        info.addressModeW = info.addressModeU;
        info.mipLodBias = 0.0f;
        info.anisotropyEnable = preset.anisotropy ? VK_TRUE : VK_FALSE;
        info.maxAnisotropy = preset.anisotropy ? preset.max_anisotropy : 1.0f;
        info.compareEnable = preset.compare_enabled ? VK_TRUE : VK_FALSE;
        info.minLod = 0.0f;
        info.maxLod = preset.max_lod;
        info.borderColor = VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK;
        info.unnormalizedCoordinates = VK_FALSE;

        out = info;
        return true;
    }
}
