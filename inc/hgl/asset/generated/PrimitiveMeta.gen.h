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
#include <hgl/scene/vulkan/assets/PrimitiveAssetSpec.h>
#include <hgl/render/contracts/PrimitiveType.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetSpec.h>

namespace hgl::asset::generated
{
    inline const char *AssetEnumName_PrimitiveType(const hgl::render::PrimitiveType v)
    { return hgl::render::GetPrimitiveTypeName(v); }

    inline bool AssetEnumParse_PrimitiveType(const char *s, hgl::render::PrimitiveType &out)
    { return hgl::render::ParsePrimitiveTypeName(s, out); }

    inline const char *AssetEnumName64_PrimitiveVariantPurpose(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::PrimitiveVariantPurpose>(v)); }

    inline bool AssetEnumParse64_PrimitiveVariantPurpose(const char *s, int64_t &out)
    {
        hgl::scene::PrimitiveVariantPurpose tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_PrimitiveType(const int64_t v)
    { return AssetEnumName_PrimitiveType(static_cast<hgl::render::PrimitiveType>(v)); }

    inline bool AssetEnumParse64_PrimitiveType(const char *s, int64_t &out)
    {
        hgl::render::PrimitiveType tmp{};
        if (!AssetEnumParse_PrimitiveType(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    extern const ClassMetaInfo Class_PrimitiveVariantSpec;
    extern const ClassMetaInfo Class_PrimitiveAssetSpec;

    inline const PropertyMetaInfo Meta_PrimitiveVariantSpec[] =
    {
        { "recipe_name", "recipe", "recipe_name", "Variant", "材质配方名（注册器按名解析）", "AnsiString", nullptr, "recipe", PropertyKind::String, PF_EditAnywhere | PF_HasAssetRef | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveVariantSpec, recipe_name), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveVariantSpec::recipe_name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "purpose", "purpose", "purpose", "Variant", "", "PrimitiveVariantPurpose", "hgl::scene::PrimitiveVariantPurpose", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveVariantSpec, purpose), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveVariantSpec::purpose)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_PrimitiveVariantPurpose, &AssetEnumName64_PrimitiveVariantPurpose },
        { "lod_index", "lod", "lod_index", "Variant", "", "uint16_t", nullptr, nullptr, PropertyKind::UInt16, PF_EditAnywhere | PF_HasRange | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveVariantSpec, lod_index), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveVariantSpec::lod_index)), 0u, 0.0, 15.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_PrimitiveVariantSpec =
    {
        "PrimitiveVariantSpec", "", "一个图元变体（`[[variants]]` 表）的声明。",
        Meta_PrimitiveVariantSpec, (uint32_t)(sizeof(Meta_PrimitiveVariantSpec) / sizeof(Meta_PrimitiveVariantSpec[0])),
        (uint32_t)sizeof(hgl::scene::PrimitiveVariantSpec), (uint32_t)alignof(hgl::scene::PrimitiveVariantSpec)
    };

    inline const PropertyMetaInfo Meta_PrimitiveAssetSpec[] =
    {
        { "schema", "schema", "schema", "Identity", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_HasRange | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveAssetSpec, schema), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveAssetSpec::schema)), 0u, 1.0, 1.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Identity", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveAssetSpec, name), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveAssetSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "geometry_path", "geometry", "geometry_path", "Binding", "几何资产定位（`AssetURI`，见上）", "OSString", nullptr, "geo", PropertyKind::String, PF_EditAnywhere | PF_HasAssetRef | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveAssetSpec, geometry_path), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveAssetSpec::geometry_path)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "recipe_name", "recipe", "recipe_name", "Binding", "主(Surface)变体配方名", "AnsiString", nullptr, "recipe", PropertyKind::String, PF_EditAnywhere | PF_HasAssetRef | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveAssetSpec, recipe_name), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveAssetSpec::recipe_name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "primitive_type", "primitive_type", "primitive_type", "Binding", "", "::hgl::render::PrimitiveType", "hgl::render::PrimitiveType", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveAssetSpec, primitive_type), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveAssetSpec::primitive_type)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_PrimitiveType, &AssetEnumName64_PrimitiveType },
        { "extra_variants", "variants", "extra_variants", "Binding", "除主变体外的其它用途(拥有)", "hgl::ManagedArray<PrimitiveVariantSpec>", nullptr, nullptr, PropertyKind::PtrArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::PrimitiveAssetSpec, extra_variants), (uint32_t)sizeof(decltype(hgl::scene::PrimitiveAssetSpec::extra_variants)), 0u, 0.0, 0.0, 0.0, &Class_PrimitiveVariantSpec, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_PrimitiveAssetSpec =
    {
        "PrimitiveAssetSpec", "", "图元资产规约（`*.primitive.toml` 解析结果，纯数据、无任何运行时句柄）。 图元资产是「几何 + 材质配方」的**绑定层**，刻意不自己做几何/材质解析： 几何交给 `GeometryAssetRegistry`，配方交给 `MaterialRecipeRegistry`， 于是同一份几何/配方可以被任意多个图元资产共享。 ```toml schema = 1 name = \"GoldSphere\" geometry = \"res/geo/sphere_64.geo.toml\"   # `.geo.toml` / `.geo` 均可 recipe   = \"Core.PBR.Lit\"                  # 主变体配方(Surface) primitive_type = \"triangles\" [[variants]]                               # 可选：额外用途变体 recipe  = \"Core.PBR.DepthOnly\" purpose = \"depth_only\" ``` `geometry` 是 `AssetURI`，接受以下全部写法（类型段省略时按几何补齐）： ``` res/geo/sphere_64.geo.toml      裸路径 file:res/geo/sphere_64.geo.toml 显式文件来源 geo:file:res/geo/x.geo.toml     显式类型 + 来源 builtin:cube                    内置预设（走 GeometryPresetLibrary） geo:builtin:cube                同上，写全类型 ``` 相对路径按**本 TOML 文件所在目录**解析；`builtin:` 是预设名，不做路径解析。",
        Meta_PrimitiveAssetSpec, (uint32_t)(sizeof(Meta_PrimitiveAssetSpec) / sizeof(Meta_PrimitiveAssetSpec[0])),
        (uint32_t)sizeof(hgl::scene::PrimitiveAssetSpec), (uint32_t)alignof(hgl::scene::PrimitiveAssetSpec)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::PrimitiveVariantSpec *) { return &Class_PrimitiveVariantSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::PrimitiveAssetSpec *) { return &Class_PrimitiveAssetSpec; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_PrimitiveVariantSpec[] = "310d721cb47b47aafb497ea488f51adf";
    inline constexpr char kSchemaFingerprint_PrimitiveAssetSpec[] = "a4df94f145e15dfdd3fb85e06a5339f0";
} // namespace hgl::asset::generated
