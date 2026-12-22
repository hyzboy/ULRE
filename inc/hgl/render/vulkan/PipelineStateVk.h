#pragma once

#include <hgl/mtl/PipelineConfig.h>

#include <vulkan/vulkan.h>

namespace hgl::render::vulkan
{
    /// 材质中立管线状态 → Vulkan 枚举的显式后端转换。
    inline VkCullModeFlags ToVkCullMode(const ::hgl::mtl::MaterialCullMode mode) noexcept
    {
        switch (mode)
        {
            case ::hgl::mtl::MaterialCullMode::None:         return VK_CULL_MODE_NONE;
            case ::hgl::mtl::MaterialCullMode::Front:        return VK_CULL_MODE_FRONT_BIT;
            case ::hgl::mtl::MaterialCullMode::Back:         return VK_CULL_MODE_BACK_BIT;
            case ::hgl::mtl::MaterialCullMode::FrontAndBack: return VK_CULL_MODE_FRONT_AND_BACK;
        }
        return static_cast<VkCullModeFlags>(static_cast<uint32_t>(mode));
    }

    inline VkCompareOp ToVkCompareOp(const ::hgl::mtl::MaterialCompareOp op) noexcept
    {
        switch (op)
        {
            case ::hgl::mtl::MaterialCompareOp::Never:          return VK_COMPARE_OP_NEVER;
            case ::hgl::mtl::MaterialCompareOp::Less:           return VK_COMPARE_OP_LESS;
            case ::hgl::mtl::MaterialCompareOp::Equal:          return VK_COMPARE_OP_EQUAL;
            case ::hgl::mtl::MaterialCompareOp::LessOrEqual:    return VK_COMPARE_OP_LESS_OR_EQUAL;
            case ::hgl::mtl::MaterialCompareOp::Greater:        return VK_COMPARE_OP_GREATER;
            case ::hgl::mtl::MaterialCompareOp::NotEqual:       return VK_COMPARE_OP_NOT_EQUAL;
            case ::hgl::mtl::MaterialCompareOp::GreaterOrEqual: return VK_COMPARE_OP_GREATER_OR_EQUAL;
            case ::hgl::mtl::MaterialCompareOp::Always:         return VK_COMPARE_OP_ALWAYS;
        }
        return static_cast<VkCompareOp>(static_cast<uint32_t>(op));
    }

    inline VkBlendFactor ToVkBlendFactor(const ::hgl::mtl::MaterialBlendFactor factor) noexcept
    {
        switch (factor)
        {
            case ::hgl::mtl::MaterialBlendFactor::Zero:             return VK_BLEND_FACTOR_ZERO;
            case ::hgl::mtl::MaterialBlendFactor::One:              return VK_BLEND_FACTOR_ONE;
            case ::hgl::mtl::MaterialBlendFactor::SrcColor:         return VK_BLEND_FACTOR_SRC_COLOR;
            case ::hgl::mtl::MaterialBlendFactor::OneMinusSrcColor: return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
            case ::hgl::mtl::MaterialBlendFactor::DstColor:         return VK_BLEND_FACTOR_DST_COLOR;
            case ::hgl::mtl::MaterialBlendFactor::OneMinusDstColor: return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
            case ::hgl::mtl::MaterialBlendFactor::SrcAlpha:         return VK_BLEND_FACTOR_SRC_ALPHA;
            case ::hgl::mtl::MaterialBlendFactor::OneMinusSrcAlpha: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            case ::hgl::mtl::MaterialBlendFactor::DstAlpha:         return VK_BLEND_FACTOR_DST_ALPHA;
            case ::hgl::mtl::MaterialBlendFactor::OneMinusDstAlpha: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
            case ::hgl::mtl::MaterialBlendFactor::SrcAlphaSaturate: return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        }
        return static_cast<VkBlendFactor>(static_cast<uint32_t>(factor));
    }
}
