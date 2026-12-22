#pragma once

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/mtl/PipelineConfig.h>

#include <vulkan/vulkan.h>

#include <cstring>

// ── Vk 枚举 ↔ 引擎文本名（采样器与旧调用方兼容层）────────────────────────────
// 覆盖：
//   material TOML pipeline.cull_mode / depth_compare_op / blend_src|blend_dst
//     —— 拼写与名值真源已迁到 inc/hgl/mtl/PipelineConfig.h 的中立表，这里只保留
//        兼容名表/Parse/Get 包装，后端转换走 PipelineStateVk.h；
//   contract/sampler.toml mag_filter / min_filter / mipmap_mode / address_mode / compare_op
//
// 口径（T1：一个枚举的名字↔值只有一份实现）：
//   ① 拼写以本表为唯一真源，**精确匹配**（与历史解析器一致，不再让 "Nearest"/"LessOrEqual"
//      这类字面量散落在解析文件里）；
//   ② 未知名一律**失败**（Parse* 返回 false），由调用方报错——不静默落默认值；
//   ③ 每个枚举配一对 Get*Name（反查，供诊断/日志）与 Parse*（正查）。
//
// 历史：此前 MaterialDefinitionFile.cpp 有 3 份手写解析器（cull_mode/compare_op/blend_src|dst）、
//   SamplerPreset.cpp 有 4 份（filter/mipmap_mode/address_mode/compare_op），
//   另有 src/Render/Vulkan/VKString.{h,cpp} 一套同类注册表（全仓 0 消费者），已于 2026-10-11 整删。

namespace hgl::mtl
{
    template<typename E>
    struct VkEnumText
    {
        E           value;
        const char *text;
    };

    template<typename E,size_t N>
    inline bool FindVkEnumText(const VkEnumText<E> (&table)[N],const char *text,E &out) noexcept
    {
        if(!text||!*text)
            return false;

        for(size_t i=0;i<N;++i)
            if(std::strcmp(text,table[i].text)==0)
            {
                out=table[i].value;
                return true;
            }

        return false;
    }

    template<typename E,size_t N>
    inline const char *FindVkEnumTextName(const VkEnumText<E> (&table)[N],const E &value) noexcept
    {
        for(size_t i=0;i<N;++i)
            if(table[i].value==value)
                return table[i].text;

        return nullptr;
    }

    // ── VkCullModeFlags（兼容包装；拼写真源 = PipelineConfig.h 中立表）──────
    inline constexpr const VkEnumText<VkCullModeFlags> kCullModeText[]=
    {
        { VK_CULL_MODE_NONE,           GetMaterialCullModeName(MaterialCullMode::None)          },
        { VK_CULL_MODE_FRONT_BIT,      GetMaterialCullModeName(MaterialCullMode::Front)         },
        { VK_CULL_MODE_BACK_BIT,       GetMaterialCullModeName(MaterialCullMode::Back)          },
        { VK_CULL_MODE_FRONT_AND_BACK, GetMaterialCullModeName(MaterialCullMode::FrontAndBack)  },
    };

    inline bool ParseVkCullMode(const char *text,VkCullModeFlags &out) noexcept
    {
        MaterialCullMode mode=MaterialCullMode::None;
        if(!ParseMaterialCullMode(text,mode))
            return false;
        out=static_cast<VkCullModeFlags>(mode);
        return true;
    }

    inline const char *GetVkCullModeName(const VkCullModeFlags &value) noexcept
    {
        return GetMaterialCullModeName(static_cast<MaterialCullMode>(static_cast<uint32_t>(value)));
    }

    // ── VkCompareOp（兼容包装；拼写/名值真源 = PipelineConfig.h 中立表）──────
    inline constexpr const VkEnumText<VkCompareOp> kCompareOpText[]=
    {
        { VK_COMPARE_OP_NEVER,            GetMaterialCompareOpName(MaterialCompareOp::Never)          },
        { VK_COMPARE_OP_LESS,             GetMaterialCompareOpName(MaterialCompareOp::Less)           },
        { VK_COMPARE_OP_EQUAL,            GetMaterialCompareOpName(MaterialCompareOp::Equal)          },
        { VK_COMPARE_OP_LESS_OR_EQUAL,    GetMaterialCompareOpName(MaterialCompareOp::LessOrEqual)    },
        { VK_COMPARE_OP_GREATER,          GetMaterialCompareOpName(MaterialCompareOp::Greater)        },
        { VK_COMPARE_OP_NOT_EQUAL,        GetMaterialCompareOpName(MaterialCompareOp::NotEqual)       },
        { VK_COMPARE_OP_GREATER_OR_EQUAL, GetMaterialCompareOpName(MaterialCompareOp::GreaterOrEqual) },
        { VK_COMPARE_OP_ALWAYS,           GetMaterialCompareOpName(MaterialCompareOp::Always)         },
    };

    inline bool ParseVkCompareOp(const char *text,VkCompareOp &out) noexcept
    {
        MaterialCompareOp op=MaterialCompareOp::Never;
        if(!ParseMaterialCompareOp(text,op))
            return false;
        out=static_cast<VkCompareOp>(op);
        return true;
    }

    inline const char *GetVkCompareOpName(const VkCompareOp &value) noexcept
    {
        return GetMaterialCompareOpName(static_cast<MaterialCompareOp>(static_cast<uint32_t>(value)));
    }

    // ── VkBlendFactor（兼容包装；拼写/名值真源 = PipelineConfig.h 中立表）────
    inline constexpr const VkEnumText<VkBlendFactor> kBlendFactorText[]=
    {
        { VK_BLEND_FACTOR_ZERO,                 GetMaterialBlendFactorName(MaterialBlendFactor::Zero)              },
        { VK_BLEND_FACTOR_ONE,                  GetMaterialBlendFactorName(MaterialBlendFactor::One)               },
        { VK_BLEND_FACTOR_SRC_COLOR,            GetMaterialBlendFactorName(MaterialBlendFactor::SrcColor)          },
        { VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR,  GetMaterialBlendFactorName(MaterialBlendFactor::OneMinusSrcColor)  },
        { VK_BLEND_FACTOR_DST_COLOR,            GetMaterialBlendFactorName(MaterialBlendFactor::DstColor)          },
        { VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR,  GetMaterialBlendFactorName(MaterialBlendFactor::OneMinusDstColor)  },
        { VK_BLEND_FACTOR_SRC_ALPHA,            GetMaterialBlendFactorName(MaterialBlendFactor::SrcAlpha)          },
        { VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,  GetMaterialBlendFactorName(MaterialBlendFactor::OneMinusSrcAlpha)  },
        { VK_BLEND_FACTOR_DST_ALPHA,            GetMaterialBlendFactorName(MaterialBlendFactor::DstAlpha)          },
        { VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,  GetMaterialBlendFactorName(MaterialBlendFactor::OneMinusDstAlpha)  },
        { VK_BLEND_FACTOR_SRC_ALPHA_SATURATE,   GetMaterialBlendFactorName(MaterialBlendFactor::SrcAlphaSaturate)  },
    };

    inline bool ParseVkBlendFactor(const char *text,VkBlendFactor &out) noexcept
    {
        MaterialBlendFactor factor=MaterialBlendFactor::Zero;
        if(!ParseMaterialBlendFactor(text,factor))
            return false;
        out=static_cast<VkBlendFactor>(factor);
        return true;
    }

    inline const char *GetVkBlendFactorName(const VkBlendFactor &value) noexcept
    {
        return GetMaterialBlendFactorName(static_cast<MaterialBlendFactor>(static_cast<uint32_t>(value)));
    }

    // ── VkFilter ────────────────────────────────────────────────────────
    inline constexpr const VkEnumText<VkFilter> kFilterText[]=
    {
        { VK_FILTER_NEAREST, "Nearest" },
        { VK_FILTER_LINEAR,  "Linear"  },
    };

    inline bool ParseVkFilter(const char *text,VkFilter &out) noexcept
    { return FindVkEnumText(kFilterText,text,out); }

    inline const char *GetVkFilterName(const VkFilter &value) noexcept
    { return FindVkEnumTextName(kFilterText,value); }

    // ── VkSamplerMipmapMode ─────────────────────────────────────────────
    inline constexpr const VkEnumText<VkSamplerMipmapMode> kSamplerMipmapModeText[]=
    {
        { VK_SAMPLER_MIPMAP_MODE_NEAREST, "Nearest" },
        { VK_SAMPLER_MIPMAP_MODE_LINEAR,  "Linear"  },
    };

    inline bool ParseVkSamplerMipmapMode(const char *text,VkSamplerMipmapMode &out) noexcept
    { return FindVkEnumText(kSamplerMipmapModeText,text,out); }

    inline const char *GetVkSamplerMipmapModeName(const VkSamplerMipmapMode &value) noexcept
    { return FindVkEnumTextName(kSamplerMipmapModeText,value); }

    // ── VkSamplerAddressMode ────────────────────────────────────────────
    inline constexpr const VkEnumText<VkSamplerAddressMode> kSamplerAddressModeText[]=
    {
        { VK_SAMPLER_ADDRESS_MODE_REPEAT,              "Repeat"            },
        { VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,     "MirroredRepeat"    },
        { VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,       "ClampToEdge"       },
        { VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER,     "ClampToBorder"     },
        { VK_SAMPLER_ADDRESS_MODE_MIRROR_CLAMP_TO_EDGE,"MirrorClampToEdge" },
    };

    inline bool ParseVkSamplerAddressMode(const char *text,VkSamplerAddressMode &out) noexcept
    { return FindVkEnumText(kSamplerAddressModeText,text,out); }

    inline const char *GetVkSamplerAddressModeName(const VkSamplerAddressMode &value) noexcept
    { return FindVkEnumTextName(kSamplerAddressModeText,value); }
}//namespace hgl::mtl
