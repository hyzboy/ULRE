// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/AssetGen/asset_gen.py 生成，请勿手工修改。
//   属性元数据表：供检查器 GUI、文档导出、严格键校验与通用格式后端消费。
//   它是「结构长什么样」的**唯一运行期真源**，与格式无关。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include <cstddef>

#include <hgl/asset/AssetObject.h>
#include <hgl/mtl/MaterialRecipeSpec.h>
#include <hgl/mtl/MaterialDomain.h>
#include <hgl/mtl/PipelineConfig.h>
#include <hgl/mtl/VertexShaderNodeConfig.h>

namespace hgl::asset::generated
{
    inline const char *AssetEnumName_MaterialCullMode(const hgl::mtl::MaterialCullMode v)
    { return hgl::mtl::GetMaterialCullModeName(v); }

    inline bool AssetEnumParse_MaterialCullMode(const char *s, hgl::mtl::MaterialCullMode &out)
    { return hgl::mtl::ParseMaterialCullMode(s, out); }

    inline const char *AssetEnumName_MaterialCompareOp(const hgl::mtl::MaterialCompareOp v)
    { return hgl::mtl::GetMaterialCompareOpName(v); }

    inline bool AssetEnumParse_MaterialCompareOp(const char *s, hgl::mtl::MaterialCompareOp &out)
    { return hgl::mtl::ParseMaterialCompareOp(s, out); }

    inline const char *AssetEnumName_MaterialBlendFactor(const hgl::mtl::MaterialBlendFactor v)
    { return hgl::mtl::GetMaterialBlendFactorName(v); }

    inline bool AssetEnumParse_MaterialBlendFactor(const char *s, hgl::mtl::MaterialBlendFactor &out)
    { return hgl::mtl::ParseMaterialBlendFactor(s, out); }

    inline const char *AssetEnumName_MaterialDomain(const hgl::mtl::MaterialDomain v)
    { return hgl::mtl::GetMaterialDomainName(v); }

    inline bool AssetEnumParse_MaterialDomain(const char *s, hgl::mtl::MaterialDomain &out)
    { return hgl::mtl::ParseMaterialDomain(s, out); }

    inline const char *AssetEnumName64_MaterialCullMode(const int64_t v)
    { return AssetEnumName_MaterialCullMode(static_cast<hgl::mtl::MaterialCullMode>(v)); }

    inline bool AssetEnumParse64_MaterialCullMode(const char *s, int64_t &out)
    {
        hgl::mtl::MaterialCullMode tmp{};
        if (!AssetEnumParse_MaterialCullMode(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_MaterialCompareOp(const int64_t v)
    { return AssetEnumName_MaterialCompareOp(static_cast<hgl::mtl::MaterialCompareOp>(v)); }

    inline bool AssetEnumParse64_MaterialCompareOp(const char *s, int64_t &out)
    {
        hgl::mtl::MaterialCompareOp tmp{};
        if (!AssetEnumParse_MaterialCompareOp(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_MaterialBlendFactor(const int64_t v)
    { return AssetEnumName_MaterialBlendFactor(static_cast<hgl::mtl::MaterialBlendFactor>(v)); }

    inline bool AssetEnumParse64_MaterialBlendFactor(const char *s, int64_t &out)
    {
        hgl::mtl::MaterialBlendFactor tmp{};
        if (!AssetEnumParse_MaterialBlendFactor(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_VertexInputMode(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::mtl::VertexInputMode>(v)); }

    inline bool AssetEnumParse64_VertexInputMode(const char *s, int64_t &out)
    {
        hgl::mtl::VertexInputMode tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_PositionMappingMode(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::mtl::PositionMappingMode>(v)); }

    inline bool AssetEnumParse64_PositionMappingMode(const char *s, int64_t &out)
    {
        hgl::mtl::PositionMappingMode tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_OrientationMode(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::mtl::OrientationMode>(v)); }

    inline bool AssetEnumParse64_OrientationMode(const char *s, int64_t &out)
    {
        hgl::mtl::OrientationMode tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_ScaleMode(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::mtl::ScaleMode>(v)); }

    inline bool AssetEnumParse64_ScaleMode(const char *s, int64_t &out)
    {
        hgl::mtl::ScaleMode tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_ProjectionMode(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::mtl::ProjectionMode>(v)); }

    inline bool AssetEnumParse64_ProjectionMode(const char *s, int64_t &out)
    {
        hgl::mtl::ProjectionMode tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_MaterialDomain(const int64_t v)
    { return AssetEnumName_MaterialDomain(static_cast<hgl::mtl::MaterialDomain>(v)); }

    inline bool AssetEnumParse64_MaterialDomain(const char *s, int64_t &out)
    {
        hgl::mtl::MaterialDomain tmp{};
        if (!AssetEnumParse_MaterialDomain(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    extern const ClassMetaInfo Class_RecipeTextureSpec;
    extern const ClassMetaInfo Class_RecipePipelineSpec;
    extern const ClassMetaInfo Class_RecipeRenderStateSpec;
    extern const ClassMetaInfo Class_RecipeFragmentSpec;
    extern const ClassMetaInfo Class_RecipeTransformSpec;
    extern const ClassMetaInfo Class_MaterialRecipeSpec;

    inline const PropertyMetaInfo Meta_RecipeTextureSpec[] =
    {
        { "texture_name", "name", "texture_name", "Texture", "TOML/GLSL 纹理名（snake_case，如 \"base_color\"）", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::RecipeTextureSpec, texture_name), (uint32_t)sizeof(decltype(hgl::mtl::RecipeTextureSpec::texture_name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "resource_id", "asset", "resource_id", "Texture", "资源标识（路径 / 资产 ID / 逻辑名）", "hgl::serialize::Presence<AnsiString>", nullptr, "tex", PropertyKind::String, PF_EditAnywhere | PF_HasAssetRef | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTextureSpec, resource_id), (uint32_t)sizeof(AnsiString), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "required", "required", "required", "Texture", "缺键取 `true`：缺失应触发显式错误", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTextureSpec, required), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "layer", "layer", "layer", "Texture", "缺键取 0；非数组纹理必须为 0", "hgl::serialize::Presence<uint32_t>", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_HasRange | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTextureSpec, layer), (uint32_t)sizeof(uint32_t), 0u, 0.0, 31.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "auto_mipmaps", "auto_mipmaps", "auto_mipmaps", "Texture", "缺键取 `false`", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTextureSpec, auto_mipmaps), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_RecipeTextureSpec =
    {
        "RecipeTextureSpec", "", "一条纹理解析声明（`[[textures]]` 表）。纯输入，不含任何运行时句柄。 除 `texture_name`（合并键）外全部是 `Presence<T>`：这既是「配方只写与领域 默认不同的键」的落地方式，也是**继承时逐字段覆盖**的前提 —— 子配方只想换 `asset` 时，父配方给的 `layer` / `auto_mipmaps` 不会被静默丢掉。",
        Meta_RecipeTextureSpec, (uint32_t)(sizeof(Meta_RecipeTextureSpec) / sizeof(Meta_RecipeTextureSpec[0])),
        (uint32_t)sizeof(hgl::mtl::RecipeTextureSpec), (uint32_t)alignof(hgl::mtl::RecipeTextureSpec)
    };

    inline const PropertyMetaInfo Meta_RecipePipelineSpec[] =
    {
        { "cull_mode", "cull_mode", "cull_mode", "Pipeline", "", "hgl::serialize::Presence<MaterialCullMode>", "hgl::mtl::MaterialCullMode", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, cull_mode), (uint32_t)sizeof(hgl::mtl::MaterialCullMode), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_MaterialCullMode, &AssetEnumName64_MaterialCullMode },
        { "depth_test", "depth_test", "depth_test", "Pipeline", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, depth_test), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "depth_write", "depth_write", "depth_write", "Pipeline", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, depth_write), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "depth_compare_op", "depth_compare_op", "depth_compare_op", "Pipeline", "", "hgl::serialize::Presence<MaterialCompareOp>", "hgl::mtl::MaterialCompareOp", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, depth_compare_op), (uint32_t)sizeof(hgl::mtl::MaterialCompareOp), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_MaterialCompareOp, &AssetEnumName64_MaterialCompareOp },
        { "alpha_blend", "alpha_blend", "alpha_blend", "Pipeline", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, alpha_blend), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "blend_src", "blend_src", "blend_src", "Pipeline", "", "hgl::serialize::Presence<MaterialBlendFactor>", "hgl::mtl::MaterialBlendFactor", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, blend_src), (uint32_t)sizeof(hgl::mtl::MaterialBlendFactor), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_MaterialBlendFactor, &AssetEnumName64_MaterialBlendFactor },
        { "blend_dst", "blend_dst", "blend_dst", "Pipeline", "", "hgl::serialize::Presence<MaterialBlendFactor>", "hgl::mtl::MaterialBlendFactor", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, blend_dst), (uint32_t)sizeof(hgl::mtl::MaterialBlendFactor), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_MaterialBlendFactor, &AssetEnumName64_MaterialBlendFactor },
        { "dynamic_line_width", "dynamic_line_width", "dynamic_line_width", "Pipeline", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, dynamic_line_width), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "overlay", "overlay", "overlay", "Pipeline", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, overlay), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "wireframe", "wireframe", "wireframe", "Pipeline", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, wireframe), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "line_width", "line_width", "line_width", "Pipeline", "", "hgl::serialize::Presence<float>", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_HasClamp | PF_HasStep | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipePipelineSpec, line_width), (uint32_t)sizeof(float), 0u, 0.0, 64.0, 0.25, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_RecipePipelineSpec =
    {
        "RecipePipelineSpec", "", "`[render_state.pipeline]` 的**逐字段**覆盖规约。 11 个字段全部是 `Presence<T>`：只写与契约默认不同的键，未写的键保留默认值。 这是 `MaterialPipelineField` 位掩码的数据来源（`present` ⇒ 掩码对应位置 1）。",
        Meta_RecipePipelineSpec, (uint32_t)(sizeof(Meta_RecipePipelineSpec) / sizeof(Meta_RecipePipelineSpec[0])),
        (uint32_t)sizeof(hgl::mtl::RecipePipelineSpec), (uint32_t)alignof(hgl::mtl::RecipePipelineSpec)
    };

    inline const PropertyMetaInfo Meta_RecipeRenderStateSpec[] =
    {
        { "alpha_test", "alpha_test", "alpha_test", "RenderState", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeRenderStateSpec, alpha_test), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "alpha_cutoff", "alpha_cutoff", "alpha_cutoff", "RenderState", "", "hgl::serialize::Presence<float>", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_HasClamp | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeRenderStateSpec, alpha_cutoff), (uint32_t)sizeof(float), 0u, 0.0, 1.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "dither", "dither", "dither", "RenderState", "", "hgl::serialize::Presence<bool>", nullptr, nullptr, PropertyKind::Bool, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeRenderStateSpec, dither), (uint32_t)sizeof(bool), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "pipeline", "pipeline", "pipeline", "RenderState", "", "hgl::serialize::Presence<RecipePipelineSpec>", nullptr, nullptr, PropertyKind::Struct, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeRenderStateSpec, pipeline), (uint32_t)sizeof(hgl::mtl::RecipePipelineSpec), 0u, 0.0, 0.0, 0.0, &Class_RecipePipelineSpec, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_RecipeRenderStateSpec =
    {
        "RecipeRenderStateSpec", "", "`[render_state]` 表：三个开关 + 一份可选的逐字段管线覆盖。",
        Meta_RecipeRenderStateSpec, (uint32_t)(sizeof(Meta_RecipeRenderStateSpec) / sizeof(Meta_RecipeRenderStateSpec[0])),
        (uint32_t)sizeof(hgl::mtl::RecipeRenderStateSpec), (uint32_t)alignof(hgl::mtl::RecipeRenderStateSpec)
    };

    inline const PropertyMetaInfo Meta_RecipeFragmentSpec[] =
    {
        { "surface_module_name", "surface_module_name", "surface_module_name", "Fragment", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::RecipeFragmentSpec, surface_module_name), (uint32_t)sizeof(decltype(hgl::mtl::RecipeFragmentSpec::surface_module_name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "samplers", "samplers", "samplers", "Fragment", "", "hgl::serialize::Presence<hgl::ManagedArray<AnsiString>>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeFragmentSpec, samplers), (uint32_t)sizeof(hgl::ManagedArray<AnsiString>), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::String, nullptr, nullptr },
        { "defines", "defines", "defines", "Fragment", "", "hgl::serialize::Presence<hgl::ManagedArray<AnsiString>>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeFragmentSpec, defines), (uint32_t)sizeof(hgl::ManagedArray<AnsiString>), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::String, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_RecipeFragmentSpec =
    {
        "RecipeFragmentSpec", "", "`[fragment]` 表：表面模块名 + 采样器/宏的**整表替换**。",
        Meta_RecipeFragmentSpec, (uint32_t)(sizeof(Meta_RecipeFragmentSpec) / sizeof(Meta_RecipeFragmentSpec[0])),
        (uint32_t)sizeof(hgl::mtl::RecipeFragmentSpec), (uint32_t)alignof(hgl::mtl::RecipeFragmentSpec)
    };

    inline const PropertyMetaInfo Meta_RecipeTransformSpec[] =
    {
        { "input", "source", "input", "Transform", "", "hgl::serialize::Presence<VertexInputMode>", "hgl::mtl::VertexInputMode", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTransformSpec, input), (uint32_t)sizeof(hgl::mtl::VertexInputMode), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_VertexInputMode, &AssetEnumName64_VertexInputMode },
        { "position_mapping", "mapping", "position_mapping", "Transform", "", "hgl::serialize::Presence<PositionMappingMode>", "hgl::mtl::PositionMappingMode", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTransformSpec, position_mapping), (uint32_t)sizeof(hgl::mtl::PositionMappingMode), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_PositionMappingMode, &AssetEnumName64_PositionMappingMode },
        { "orientation", "orientation", "orientation", "Transform", "", "hgl::serialize::Presence<OrientationMode>", "hgl::mtl::OrientationMode", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTransformSpec, orientation), (uint32_t)sizeof(hgl::mtl::OrientationMode), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_OrientationMode, &AssetEnumName64_OrientationMode },
        { "scale", "scale", "scale", "Transform", "", "hgl::serialize::Presence<ScaleMode>", "hgl::mtl::ScaleMode", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTransformSpec, scale), (uint32_t)sizeof(hgl::mtl::ScaleMode), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ScaleMode, &AssetEnumName64_ScaleMode },
        { "projection", "projection", "projection", "Transform", "", "hgl::serialize::Presence<ProjectionMode>", "hgl::mtl::ProjectionMode", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers | PF_Presence, (uint32_t)offsetof(hgl::mtl::RecipeTransformSpec, projection), (uint32_t)sizeof(hgl::mtl::ProjectionMode), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ProjectionMode, &AssetEnumName64_ProjectionMode },
    };

    inline const ClassMetaInfo Class_RecipeTransformSpec =
    {
        "RecipeTransformSpec", "", "`[transform]` 表：顶点着色器 PCG 节点配置的逐字段覆盖。",
        Meta_RecipeTransformSpec, (uint32_t)(sizeof(Meta_RecipeTransformSpec) / sizeof(Meta_RecipeTransformSpec[0])),
        (uint32_t)sizeof(hgl::mtl::RecipeTransformSpec), (uint32_t)alignof(hgl::mtl::RecipeTransformSpec)
    };

    inline const PropertyMetaInfo Meta_MaterialRecipeSpec[] =
    {
        { "schema", "schema", "schema", "Identity", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_HasRange | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, schema), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::schema)), 0u, 1.0, 1.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Identity", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, name), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "parent", "parent", "parent", "Identity", "", "AnsiString", nullptr, "rcp", PropertyKind::String, PF_EditAnywhere | PF_HasAssetRef | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, parent), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::parent)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "domain", "domain", "domain", "Identity", "", "MaterialDomain", "hgl::mtl::MaterialDomain", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, domain), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::domain)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_MaterialDomain, &AssetEnumName64_MaterialDomain },
        { "fragment", "fragment", "fragment", "Fragment", "", "RecipeFragmentSpec", nullptr, nullptr, PropertyKind::Struct, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, fragment), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::fragment)), 0u, 0.0, 0.0, 0.0, &Class_RecipeFragmentSpec, PropertyKind::None, nullptr, nullptr },
        { "transform", "transform", "transform", "Transform", "", "RecipeTransformSpec", nullptr, nullptr, PropertyKind::Struct, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, transform), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::transform)), 0u, 0.0, 0.0, 0.0, &Class_RecipeTransformSpec, PropertyKind::None, nullptr, nullptr },
        { "render_state", "render_state", "render_state", "RenderState", "", "RecipeRenderStateSpec", nullptr, nullptr, PropertyKind::Struct, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, render_state), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::render_state)), 0u, 0.0, 0.0, 0.0, &Class_RecipeRenderStateSpec, PropertyKind::None, nullptr, nullptr },
        { "textures", "textures", "textures", "Texture", "", "hgl::ManagedArray<RecipeTextureSpec>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialRecipeSpec, textures), (uint32_t)sizeof(decltype(hgl::mtl::MaterialRecipeSpec::textures)), 0u, 0.0, 0.0, 0.0, &Class_RecipeTextureSpec, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialRecipeSpec =
    {
        "MaterialRecipeSpec", "", "一份材质配方文件的完整字段规约。 与运行时的 `MaterialRecipe`（`inc/hgl/mtl/MaterialRecipe.h`）刻意分开： `MaterialRecipe` 带运行时句柄（`TextureAsset*`、SSBO 绑定）与已解析的 `VertexShaderNodeConfig`，不是纯数据也算不出稳定哈希；本结构是纯 POD， 只回答「文件里写了什么」。",
        Meta_MaterialRecipeSpec, (uint32_t)(sizeof(Meta_MaterialRecipeSpec) / sizeof(Meta_MaterialRecipeSpec[0])),
        (uint32_t)sizeof(hgl::mtl::MaterialRecipeSpec), (uint32_t)alignof(hgl::mtl::MaterialRecipeSpec)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::RecipeTextureSpec *) { return &Class_RecipeTextureSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::RecipePipelineSpec *) { return &Class_RecipePipelineSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::RecipeRenderStateSpec *) { return &Class_RecipeRenderStateSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::RecipeFragmentSpec *) { return &Class_RecipeFragmentSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::RecipeTransformSpec *) { return &Class_RecipeTransformSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::MaterialRecipeSpec *) { return &Class_MaterialRecipeSpec; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_RecipeTextureSpec[] = "906f7c6870da2b0fc7bd195076ea78ea";
    inline constexpr char kSchemaFingerprint_RecipePipelineSpec[] = "aa40fd664ea9d1c3b6d481e0cb49688e";
    inline constexpr char kSchemaFingerprint_RecipeRenderStateSpec[] = "f80887237c178059b0027172f7c2a35f";
    inline constexpr char kSchemaFingerprint_RecipeFragmentSpec[] = "80877782ca806a512dcb7748e871e732";
    inline constexpr char kSchemaFingerprint_RecipeTransformSpec[] = "98d946c3d624a60cf369ffbb421e0448";
    inline constexpr char kSchemaFingerprint_MaterialRecipeSpec[] = "aab6230451536ce3f200b7f3a1d82b97";
} // namespace hgl::asset::generated
