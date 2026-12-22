#pragma once

#include <hgl/util/hash/FNV1a.h>
#include <hgl/mtl/RenderLayer.h>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace hgl::mtl
{
    // ── 中立管线状态枚举（数值与历史 Vulkan 枚举逐值一致，保持哈希/比较兼容）──
    enum class MaterialCullMode : uint32_t
    {
        None = 0,
        Front = 1,
        Back = 2,
        FrontAndBack = 3,
    };

    enum class MaterialCompareOp : uint32_t
    {
        Never = 0,
        Less = 1,
        Equal = 2,
        LessOrEqual = 3,
        Greater = 4,
        NotEqual = 5,
        GreaterOrEqual = 6,
        Always = 7,
    };

    enum class MaterialBlendFactor : uint32_t
    {
        Zero = 0,
        One = 1,
        SrcColor = 2,
        OneMinusSrcColor = 3,
        DstColor = 4,
        OneMinusDstColor = 5,
        SrcAlpha = 6,
        OneMinusSrcAlpha = 7,
        DstAlpha = 8,
        OneMinusDstAlpha = 9,
        // 10-13 为 Vulkan 的 Constant* 因子，材质拼写表未暴露；保留数值空洞以对齐 VkBlendFactor。
        SrcAlphaSaturate = 14,
    };

    template<typename E>
    struct MaterialEnumText
    {
        E           value;
        const char *text;
    };

    inline bool MaterialEnumTextEquals(const char *a, const char *b) noexcept
    {
        if (!a || !b)
            return false;

        for (size_t i = 0;; ++i)
        {
            if (a[i] != b[i])
                return false;
            if (a[i] == '\0')
                return true;
        }
    }

    template<typename E, size_t N>
    inline bool FindMaterialEnumText(const MaterialEnumText<E> (&table)[N],
                                     const char *text, E &out) noexcept
    {
        if (!text || !*text)
            return false;

        for (size_t i = 0; i < N; ++i)
        {
            if (MaterialEnumTextEquals(text, table[i].text))
            {
                out = table[i].value;
                return true;
            }
        }

        return false;
    }

    template<typename E, size_t N>
    constexpr const char *FindMaterialEnumTextName(const MaterialEnumText<E> (&table)[N],
                                                   const E value) noexcept
    {
        for (size_t i = 0; i < N; ++i)
            if (table[i].value == value)
                return table[i].text;

        return nullptr;
    }

    /// 材质管线枚举的**唯一中立拼写表**（TOML 精确匹配；未知名返回 false）。
    inline constexpr const MaterialEnumText<MaterialCullMode> kMaterialCullModeText[] =
    {
        { MaterialCullMode::None,          "None"         },
        { MaterialCullMode::Front,         "Front"        },
        { MaterialCullMode::Back,          "Back"         },
        { MaterialCullMode::FrontAndBack,  "FrontAndBack" },
    };

    inline bool ParseMaterialCullMode(const char *text, MaterialCullMode &out) noexcept
    { return FindMaterialEnumText(kMaterialCullModeText, text, out); }

    inline constexpr const char *GetMaterialCullModeName(const MaterialCullMode value) noexcept
    { return FindMaterialEnumTextName(kMaterialCullModeText, value); }

    inline constexpr const MaterialEnumText<MaterialCompareOp> kMaterialCompareOpText[] =
    {
        { MaterialCompareOp::Never,          "Never"          },
        { MaterialCompareOp::Less,           "Less"           },
        { MaterialCompareOp::Equal,          "Equal"          },
        { MaterialCompareOp::LessOrEqual,    "LessOrEqual"    },
        { MaterialCompareOp::Greater,        "Greater"        },
        { MaterialCompareOp::NotEqual,       "NotEqual"       },
        { MaterialCompareOp::GreaterOrEqual, "GreaterOrEqual" },
        { MaterialCompareOp::Always,         "Always"         },
    };

    inline bool ParseMaterialCompareOp(const char *text, MaterialCompareOp &out) noexcept
    { return FindMaterialEnumText(kMaterialCompareOpText, text, out); }

    inline constexpr const char *GetMaterialCompareOpName(const MaterialCompareOp value) noexcept
    { return FindMaterialEnumTextName(kMaterialCompareOpText, value); }

    inline constexpr const MaterialEnumText<MaterialBlendFactor> kMaterialBlendFactorText[] =
    {
        { MaterialBlendFactor::Zero,              "Zero"              },
        { MaterialBlendFactor::One,               "One"               },
        { MaterialBlendFactor::SrcColor,          "SrcColor"          },
        { MaterialBlendFactor::OneMinusSrcColor,  "OneMinusSrcColor"  },
        { MaterialBlendFactor::DstColor,          "DstColor"          },
        { MaterialBlendFactor::OneMinusDstColor,  "OneMinusDstColor"  },
        { MaterialBlendFactor::SrcAlpha,          "SrcAlpha"          },
        { MaterialBlendFactor::OneMinusSrcAlpha,  "OneMinusSrcAlpha"  },
        { MaterialBlendFactor::DstAlpha,          "DstAlpha"          },
        { MaterialBlendFactor::OneMinusDstAlpha,  "OneMinusDstAlpha"  },
        { MaterialBlendFactor::SrcAlphaSaturate,  "SrcAlphaSaturate"  },
    };

    inline bool ParseMaterialBlendFactor(const char *text, MaterialBlendFactor &out) noexcept
    { return FindMaterialEnumText(kMaterialBlendFactorText, text, out); }

    inline constexpr const char *GetMaterialBlendFactorName(const MaterialBlendFactor value) noexcept
    { return FindMaterialEnumTextName(kMaterialBlendFactorText, value); }

    /// 兼容字段载体：内部只存中立枚举值；允许旧 Vulkan 枚举常量直接比较/赋值，
    /// 后端必须经显式 ToVk* 转换，不把 Vulkan 类型带进中立头。
    template<typename EnumType>
    struct MaterialEnumField
    {
        EnumType value{};

        constexpr MaterialEnumField() noexcept = default;
        constexpr MaterialEnumField(const EnumType v) noexcept : value(v) {}

        template<typename LegacyEnum,
                 std::enable_if_t<std::is_enum_v<LegacyEnum>, int> = 0>
        constexpr MaterialEnumField(const LegacyEnum legacy) noexcept
            : value(static_cast<EnumType>(static_cast<uint32_t>(legacy)))
        {
        }

        template<typename LegacyEnum,
                 std::enable_if_t<std::is_enum_v<LegacyEnum>, int> = 0>
        constexpr MaterialEnumField &operator=(const LegacyEnum legacy) noexcept
        {
            value = static_cast<EnumType>(static_cast<uint32_t>(legacy));
            return *this;
        }

        constexpr operator EnumType() const noexcept { return value; }

        friend constexpr bool operator==(const MaterialEnumField &a, const MaterialEnumField &b) noexcept
        { return a.value == b.value; }
        friend constexpr bool operator!=(const MaterialEnumField &a, const MaterialEnumField &b) noexcept
        { return a.value != b.value; }
        friend constexpr bool operator<(const MaterialEnumField &a, const MaterialEnumField &b) noexcept
        { return a.value < b.value; }
        friend constexpr bool operator<=(const MaterialEnumField &a, const MaterialEnumField &b) noexcept
        { return a.value <= b.value; }
        friend constexpr bool operator>(const MaterialEnumField &a, const MaterialEnumField &b) noexcept
        { return a.value > b.value; }
        friend constexpr bool operator>=(const MaterialEnumField &a, const MaterialEnumField &b) noexcept
        { return a.value >= b.value; }

        template<typename LegacyEnum,
                 std::enable_if_t<std::is_enum_v<LegacyEnum>, int> = 0>
        friend constexpr bool operator==(const MaterialEnumField &a, const LegacyEnum b) noexcept
        { return static_cast<uint32_t>(a.value) == static_cast<uint32_t>(b); }

        template<typename LegacyEnum,
                 std::enable_if_t<std::is_enum_v<LegacyEnum>, int> = 0>
        friend constexpr bool operator==(const LegacyEnum a, const MaterialEnumField &b) noexcept
        { return static_cast<uint32_t>(a) == static_cast<uint32_t>(b.value); }

        template<typename LegacyEnum,
                 std::enable_if_t<std::is_enum_v<LegacyEnum>, int> = 0>
        friend constexpr bool operator!=(const MaterialEnumField &a, const LegacyEnum b) noexcept
        { return static_cast<uint32_t>(a.value) != static_cast<uint32_t>(b); }

        template<typename LegacyEnum,
                 std::enable_if_t<std::is_enum_v<LegacyEnum>, int> = 0>
        friend constexpr bool operator!=(const LegacyEnum a, const MaterialEnumField &b) noexcept
        { return static_cast<uint32_t>(a) != static_cast<uint32_t>(b.value); }
    };

    static_assert(sizeof(MaterialEnumField<MaterialCullMode>) == sizeof(MaterialCullMode));
    static_assert(sizeof(MaterialEnumField<MaterialCompareOp>) == sizeof(MaterialCompareOp));
    static_assert(sizeof(MaterialEnumField<MaterialBlendFactor>) == sizeof(MaterialBlendFactor));

    /**
     * CN: 材质管线配置（纯数据，替代旧的 PipelinePreset 枚举）。
     *     所有字段均为显式声明，不再由系统自动猜测（如“VEC2 输入即 2D”）。
     * EN: Material pipeline configuration (pure data, replacing the old PipelinePreset enum).
     *     All fields are explicitly declared; the system no longer guesses from shader inputs.
     */
    struct MaterialPipelineConfig
    {
        MaterialEnumField<MaterialCullMode> cull_mode{MaterialCullMode::Back};  // 剔除模式
        bool depth_test = true;                                     // 深度测试
        bool depth_write = true;                                    // 深度写入
        MaterialEnumField<MaterialCompareOp> depth_compare_op{MaterialCompareOp::GreaterOrEqual};  // 深度比较（引擎 Vulkan RH_ZO 默认）
        bool alpha_blend = false;                                   // 颜色混合
        MaterialEnumField<MaterialBlendFactor> blend_src{MaterialBlendFactor::SrcAlpha};        // 混合源因子
        MaterialEnumField<MaterialBlendFactor> blend_dst{MaterialBlendFactor::OneMinusSrcAlpha};  // 混合目标因子
        float line_width = 1.0f;                                    // 线宽（启用动态线宽时由命令缓冲覆盖）
        bool dynamic_line_width = false;                            // 启用动态线宽
        bool overlay = false;                                       // 覆盖层渲染路径（替代 IsOverlayPipelinePreset）
        bool wireframe = false;                                     // 线框多边形模式
        RenderLayer render_layer = RenderLayer::Scene;              // 固定渲染分段（Scene/Gizmo/UI2D/Overlay）
    };//struct MaterialPipelineConfig

    inline bool operator==(const MaterialPipelineConfig &lhs,
                           const MaterialPipelineConfig &rhs) noexcept
    {
        return lhs.cull_mode == rhs.cull_mode
            && lhs.depth_test == rhs.depth_test
            && lhs.depth_write == rhs.depth_write
            && lhs.depth_compare_op == rhs.depth_compare_op
            && lhs.alpha_blend == rhs.alpha_blend
            && lhs.blend_src == rhs.blend_src
            && lhs.blend_dst == rhs.blend_dst
            && lhs.line_width == rhs.line_width
            && lhs.dynamic_line_width == rhs.dynamic_line_width
            && lhs.overlay == rhs.overlay
            && lhs.wireframe == rhs.wireframe
            && lhs.render_layer == rhs.render_layer;
    }

    inline bool operator!=(const MaterialPipelineConfig &lhs,
                           const MaterialPipelineConfig &rhs) noexcept
    {
        return !(lhs == rhs);
    }

    /**
     * 严格弱序（供有序容器 / 合批键的 `operator<` 使用）。
     * 与 `operator==` 逐字段对齐：相等 ⇒ 两个方向都返回 false。
     * 哈希（`HashMaterialPipelineConfig`）不能替代它——哈希相等不代表配置相同。
     */
    inline bool LessMaterialPipelineConfig(const MaterialPipelineConfig &lhs,
                                           const MaterialPipelineConfig &rhs) noexcept
    {
        if (lhs.cull_mode          != rhs.cull_mode         ) return lhs.cull_mode          < rhs.cull_mode;
        if (lhs.depth_test         != rhs.depth_test        ) return lhs.depth_test         < rhs.depth_test;
        if (lhs.depth_write        != rhs.depth_write       ) return lhs.depth_write        < rhs.depth_write;
        if (lhs.depth_compare_op   != rhs.depth_compare_op  ) return lhs.depth_compare_op   < rhs.depth_compare_op;
        if (lhs.alpha_blend        != rhs.alpha_blend       ) return lhs.alpha_blend        < rhs.alpha_blend;
        if (lhs.blend_src          != rhs.blend_src         ) return lhs.blend_src          < rhs.blend_src;
        if (lhs.blend_dst          != rhs.blend_dst         ) return lhs.blend_dst          < rhs.blend_dst;
        if (lhs.line_width         != rhs.line_width        ) return lhs.line_width         < rhs.line_width;
        if (lhs.dynamic_line_width != rhs.dynamic_line_width) return lhs.dynamic_line_width < rhs.dynamic_line_width;
        if (lhs.overlay            != rhs.overlay           ) return lhs.overlay            < rhs.overlay;
        if (lhs.wireframe          != rhs.wireframe         ) return lhs.wireframe          < rhs.wireframe;
        return lhs.render_layer < rhs.render_layer;
    }

    /**
     * `MaterialPipelineConfig` 的**字段存在性**位掩码。
     *
     * 配方里的 `[render_state.pipeline]` 是**局部覆盖**：作者只写与默认不同的键，
     * 未写的字段保留契约/结构体默认值。掩码记录「哪些字段被显式声明过」，
     * 是唯一能让 `false` / `0` / `None` 这类合法取值与「没写」区分开的机制
     * （不能拿字段值本身当哨兵）。
     */
    enum class MaterialPipelineField : uint16_t
    {
        CullMode         = 1u << 0,
        DepthTest        = 1u << 1,
        DepthWrite       = 1u << 2,
        DepthCompareOp   = 1u << 3,
        AlphaBlend       = 1u << 4,
        BlendSrc         = 1u << 5,
        BlendDst         = 1u << 6,
        LineWidth        = 1u << 7,
        DynamicLineWidth = 1u << 8,
        Overlay          = 1u << 9,
        Wireframe        = 1u << 10,
        RenderLayer      = 1u << 11,
    };

    using MaterialPipelineFieldMask = uint16_t;

    /** 全部 12 个字段都显式声明（= 整份配置替换）*/
    constexpr MaterialPipelineFieldMask kMaterialPipelineAllFields = 0xFFFu;

    inline bool MaterialPipelineHas(const MaterialPipelineFieldMask mask,
                                    const MaterialPipelineField field) noexcept
    {
        return (mask & static_cast<MaterialPipelineFieldMask>(field)) != 0;
    }

    /** 按掩码把 `over` 中**已声明**的字段盖到 `base` 上（`mask == 0` ⇒ 不动）*/
    inline void MergeMaterialPipelineConfig(MaterialPipelineConfig &base,
                                            const MaterialPipelineConfig &over,
                                            const MaterialPipelineFieldMask mask) noexcept
    {
        if (MaterialPipelineHas(mask, MaterialPipelineField::CullMode        )) base.cull_mode          = over.cull_mode;
        if (MaterialPipelineHas(mask, MaterialPipelineField::DepthTest       )) base.depth_test         = over.depth_test;
        if (MaterialPipelineHas(mask, MaterialPipelineField::DepthWrite      )) base.depth_write        = over.depth_write;
        if (MaterialPipelineHas(mask, MaterialPipelineField::DepthCompareOp  )) base.depth_compare_op   = over.depth_compare_op;
        if (MaterialPipelineHas(mask, MaterialPipelineField::AlphaBlend      )) base.alpha_blend        = over.alpha_blend;
        if (MaterialPipelineHas(mask, MaterialPipelineField::BlendSrc        )) base.blend_src          = over.blend_src;
        if (MaterialPipelineHas(mask, MaterialPipelineField::BlendDst        )) base.blend_dst          = over.blend_dst;
        if (MaterialPipelineHas(mask, MaterialPipelineField::LineWidth       )) base.line_width         = over.line_width;
        if (MaterialPipelineHas(mask, MaterialPipelineField::DynamicLineWidth)) base.dynamic_line_width = over.dynamic_line_width;
        if (MaterialPipelineHas(mask, MaterialPipelineField::Overlay         )) base.overlay            = over.overlay;
        if (MaterialPipelineHas(mask, MaterialPipelineField::Wireframe       )) base.wireframe          = over.wireframe;
        if (MaterialPipelineHas(mask, MaterialPipelineField::RenderLayer     )) base.render_layer       = over.render_layer;
    }

    /**
     * The single render-state payload consumed by both shader generation and
     * Vulkan pipeline creation.  Material definitions provide the defaults;
     * recipes are resolved into this value before either backend is called.
     */
    struct ResolvedMaterialRenderState
    {
        bool alpha_test = false;
        float alpha_cutoff = 0.5f;
        bool dither = false;
        MaterialPipelineConfig pipeline_config;
    };

    struct MaterialRenderStateOverrides
    {
        bool has_alpha_test = false;
        bool alpha_test = false;
        bool has_alpha_cutoff = false;
        float alpha_cutoff = 0.5f;
        bool has_dither = false;
        bool dither = false;
        bool has_pipeline_config = false;
        MaterialPipelineConfig pipeline_config;
        /**
         * `pipeline_config` 中**哪些字段被显式声明**。
         *
         * `0` = 没有逐字段信息：`pipeline_config` 当作**整份配置**使用
         *      （C++ 侧直接赋值 / `NormalizeRecipe` 回写的既有用法）。
         * `kMaterialPipelineAllFields` = 同样整份替换，但语义上是「全写了」。
         * 其余值 = 局部覆盖，只盖已声明的位。
         *
         * ⚠ 掩码**不进** `HashMaterialRecipe`：归一化后掩码恒为 `0`、字段值已是
         * 合成后的权威值，值集合本身就足以构成身份；把掩码折进哈希只会让
         * 「同一份状态、不同书写方式」分裂成不同键。
         */
        MaterialPipelineFieldMask pipeline_config_mask = 0;
    };

    // ── 便捷构造器（每个都返回完整可用的配置，作者可在其上再任意修改字段）──

    inline MaterialPipelineConfig MakeSolid3DConfig()
    {
        return MaterialPipelineConfig{};
    }

    inline MaterialPipelineConfig MakeLineMeshConfig()
    {
        // Line mesh shader（P2：line-to-quad）——quad 三角形绕序不定（clip 空间偏移可能翻转），
        // 必须双面绘制（cull off）；深度行为与 Solid3D 一致（test+write）。
        MaterialPipelineConfig config;
        config.cull_mode = MaterialCullMode::None;
        return config;
    }

    inline MaterialPipelineConfig MakeAlpha3DConfig()
    {
        MaterialPipelineConfig config;
        config.alpha_blend = true;
        return config;
    }

    inline MaterialPipelineConfig MakeGizmoOverlayConfig()
    {
        MaterialPipelineConfig config;
        config.cull_mode = MaterialCullMode::None;
        config.depth_write = false;
        config.depth_compare_op = MaterialCompareOp::Always;
        config.overlay = true;
        config.render_layer = RenderLayer::Gizmo;
        return config;
    }

    inline MaterialPipelineConfig MakeSolid2DConfig()
    {
        MaterialPipelineConfig config;
        config.cull_mode = MaterialCullMode::None;
        config.depth_test = false;
        config.depth_write = false;
        config.depth_compare_op = MaterialCompareOp::Always;
        config.overlay = true;
        config.render_layer = RenderLayer::UI2D;
        return config;
    }

    inline MaterialPipelineConfig MakeAlpha2DConfig()
    {
        MaterialPipelineConfig config = MakeSolid2DConfig();
        config.alpha_blend = true;
        return config;
    }

    inline MaterialPipelineConfig MakeSkyConfig()
    {
        MaterialPipelineConfig config;
        // Sky geometry is viewed from inside; winding is not a visibility filter.
        config.cull_mode = MaterialCullMode::None;
        config.depth_write = false;
        return config;
    }

    inline MaterialPipelineConfig MakeSkyCubeSphereConfig()
    {
        MaterialPipelineConfig config = MakeSkyConfig();
        // This sample uses a dedicated face-culling mode instead of the inside-view sky default.
        config.cull_mode = MaterialCullMode::Front;
        return config;
    }

    inline uint64_t HashMaterialPipelineConfig(const MaterialPipelineConfig &config) noexcept
    {
        hgl::hash::FNV1aHasher64 h;

        h << config.cull_mode.value
          << config.depth_test
          << config.depth_write
          << config.depth_compare_op.value
          << config.alpha_blend
          << config.blend_src.value
          << config.blend_dst.value
          << config.line_width
          << config.dynamic_line_width
          << config.overlay
          << config.wireframe
          << config.render_layer;

        return h;
    }

    inline uint64_t HashResolvedMaterialRenderState(
        const ResolvedMaterialRenderState &state) noexcept
    {
        hgl::hash::FNV1aHasher64 h;

        h << state.alpha_test
          << state.alpha_cutoff
          << state.dither
          << HashMaterialPipelineConfig(state.pipeline_config);

        return h;
    }
}//namespace hgl::mtl
