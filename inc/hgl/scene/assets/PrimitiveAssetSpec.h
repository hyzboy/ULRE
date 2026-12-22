#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/contracts/PrimitiveType.h>
#include <hgl/asset/AssetAnnotation.h>
#include <hgl/serialize/EnumMeta.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/String.h>

namespace hgl::scene
{
    enum class PrimitiveVariantPurpose : uint8_t
    {
        Surface = 0,
        DepthOnly,
        ShadowCaster,
        Picking,
        Debug
    };

    /// 一个图元变体（`[[variants]]` 表）的声明。
    struct HGL_ASSET_STRUCT PrimitiveVariantSpec
    {
        HGL_PROPERTY(EditAnywhere, Category = "Variant", AssetRef = "recipe", Key = "recipe")
        AnsiString              recipe_name;                ///<材质配方名（注册器按名解析）

        HGL_PROPERTY(EditAnywhere, Category = "Variant")
        PrimitiveVariantPurpose purpose = PrimitiveVariantPurpose::Surface;

        /// TOML 里的键历史上是 `lod`，字段名是 `lod_index` —— 用 `Key` 覆盖键名，
        /// 既不改 TOML 契约，也不改 C++ 命名。
        HGL_PROPERTY(EditAnywhere, Category = "Variant", Key = "lod", Range(0, 15))
        uint16_t                lod_index = 0;
    };

    /**
     * 图元资产规约（`*.primitive.toml` 解析结果，纯数据、无任何运行时句柄）。
     *
     * 图元资产是「几何 + 材质配方」的**绑定层**，刻意不自己做几何/材质解析：
     * 几何交给 `GeometryAssetRegistry`，配方交给 `MaterialRecipeRegistry`，
     * 于是同一份几何/配方可以被任意多个图元资产共享。
     *
     * ```toml
     * schema = 1
     * name = "GoldSphere"
     * geometry = "res/geo/sphere_64.geo.toml"   # `.geo.toml` / `.geo` 均可
     * recipe   = "Core.PBR.Lit"                  # 主变体配方(Surface)
     * primitive_type = "triangles"
     *
     * [[variants]]                               # 可选：额外用途变体
     * recipe  = "Core.PBR.DepthOnly"
     * purpose = "depth_only"
     * ```
     *
     * `geometry` 是 `AssetURI`，接受以下全部写法（类型段省略时按几何补齐）：
     *
     * ```
     * res/geo/sphere_64.geo.toml      裸路径
     * file:res/geo/sphere_64.geo.toml 显式文件来源
     * geo:file:res/geo/x.geo.toml     显式类型 + 来源
     * builtin:cube                    内置预设（走 GeometryPresetLibrary）
     * geo:builtin:cube                同上，写全类型
     * ```
     *
     * 相对路径按**本 TOML 文件所在目录**解析；`builtin:` 是预设名，不做路径解析。
     */
    struct HGL_ASSET_STRUCT PrimitiveAssetSpec
    {
        /// 版本号。当前只接受 1，判断留在解析层（这是跨字段业务规则）。
        /// 缺省值取 0 而不是 1：这样「键不存在」与「写错版本」都能被同一个
        /// `schema != 1` 判定挡住，不会因为缺省值而静默放行。
        HGL_PROPERTY(EditAnywhere, Category = "Identity", Range(1, 1))
        uint32_t    schema = 0;

        HGL_PROPERTY(EditAnywhere, Category = "Identity")
        AnsiString  name;

        HGL_PROPERTY(EditAnywhere, Category = "Binding", AssetRef = "geo", Key = "geometry")
        OSString    geometry_path;                              ///<几何资产定位（`AssetURI`，见上）

        HGL_PROPERTY(EditAnywhere, Category = "Binding", AssetRef = "recipe", Key = "recipe")
        AnsiString  recipe_name;                                ///<主(Surface)变体配方名

        HGL_PROPERTY(EditAnywhere, Category = "Binding")
        ::hgl::render::PrimitiveType primitive_type = ::hgl::render::PrimitiveType::Triangles;

        /// TOML 里的键是 `[[variants]]`，字段名是 `extra_variants` —— 用 `Key`
        /// 覆盖键名，既保住「主变体不在这个数组里」的语义，也不改 TOML 契约。
        HGL_PROPERTY(EditAnywhere, Category = "Binding", Key = "variants")
        hgl::ManagedArray<PrimitiveVariantSpec> extra_variants;  ///<除主变体外的其它用途(拥有)

        bool IsValid() const { return !geometry_path.IsEmpty() && !recipe_name.IsEmpty(); }
    };

    // 名字↔值的唯一真源 = 文件末尾的 `HGL_ENUM_BEGIN(hgl::scene::PrimitiveVariantPurpose)`
    // 登记块（见 `hgl::serialize::EnumNameOf` / `EnumParse`）。
}//namespace hgl::scene

// ── 枚举登记（拼写与 GUI 说明的唯一真源）─────────────────────────────────────

HGL_ENUM_BEGIN(hgl::scene::PrimitiveVariantPurpose)
    HGL_ENUM_ITEM_NAME(Surface,      "surface",       "表面渲染变体（默认）")
    HGL_ENUM_ITEM_NAME(DepthOnly,    "depth_only",    "仅深度变体（阴影/深度预填）")
    HGL_ENUM_ITEM_NAME(ShadowCaster, "shadow_caster", "投影体变体")
    HGL_ENUM_ITEM_NAME(Picking,      "picking",       "拾取变体（ID 写入）")
    HGL_ENUM_ITEM_NAME(Debug,        "debug",         "调试变体")
HGL_ENUM_END(hgl::scene::PrimitiveVariantPurpose)
