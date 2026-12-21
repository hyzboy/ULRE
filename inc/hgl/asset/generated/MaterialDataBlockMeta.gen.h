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
#include <hgl/scene/assets/MaterialDataBlockSpec.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>

namespace hgl::asset::generated
{
    inline const char *AssetEnumName64_GlobalSSBOType(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::GlobalSSBOType>(v)); }

    inline bool AssetEnumParse64_GlobalSSBOType(const char *s, int64_t &out)
    {
        hgl::scene::GlobalSSBOType tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    extern const ClassMetaInfo Class_MaterialDataRowSpec;
    extern const ClassMetaInfo Class_MaterialDataBlockSpec;

    inline const PropertyMetaInfo Meta_MaterialDataRowSpec[] =
    {
        { "base_color", "base_color", "base_color", "PBR", "基础颜色", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, base_color), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::base_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "metallic", "metallic", "metallic", "PBR", "金属度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, metallic), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::metallic)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "roughness", "roughness", "roughness", "PBR", "粗糙度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, roughness), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "normal_scale", "normal_scale", "normal_scale", "PBR", "法线强度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, normal_scale), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::normal_scale)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "fresnel", "fresnel", "fresnel", "PBR", "菲涅尔", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, fresnel), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::fresnel)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "color", "color", "color", "Emissive", "自发光颜色", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, color), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "trans_color", "trans_color", "trans_color", "Transmission", "透射色（落盘时打包成 unorm4x8）", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, trans_color), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::trans_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "clearcoat", "clearcoat", "clearcoat", "PBRAdvanced", "清漆强度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, clearcoat), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::clearcoat)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "clearcoat_roughness", "clearcoat_roughness", "clearcoat_roughness", "PBRAdvanced", "清漆层粗糙度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, clearcoat_roughness), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::clearcoat_roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sheen_color", "sheen_color", "sheen_color", "PBRAdvanced", "绒毛色（落盘时打包成 unorm4x8，默认全 0 禁用）", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, sheen_color), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::sheen_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sheen_roughness", "sheen_roughness", "sheen_roughness", "PBRAdvanced", "绒毛粗糙度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, sheen_roughness), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::sheen_roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "anisotropy", "anisotropy", "anisotropy", "PBRAdvanced", "各向异性强度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, anisotropy), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::anisotropy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "subsurface_power", "subsurface_power", "subsurface_power", "PBRAdvanced", "次表面 wrap 权重（0 = 关闭）", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, subsurface_power), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::subsurface_power)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "thickness", "thickness", "thickness", "PBRAdvanced", "厚度（背光穿透衰减）", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataRowSpec, thickness), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataRowSpec::thickness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialDataRowSpec =
    {
        "MaterialDataRowSpec", "", "一行材质数据的**授权形态**（四种内容行的并集）。 缺省值与 `PBRSurfaceRow` / `EmissiveSurfaceRow` / `TransmissionSurfaceRow` / `PBRAdvancedSurfaceRow` 的类内缺省值保持一致：文件里不写的键，落到 GPU 上必须与 C++ 直接构造该行得到的字节完全相同。",
        Meta_MaterialDataRowSpec, (uint32_t)(sizeof(Meta_MaterialDataRowSpec) / sizeof(Meta_MaterialDataRowSpec[0])),
        (uint32_t)sizeof(hgl::scene::MaterialDataRowSpec), (uint32_t)alignof(hgl::scene::MaterialDataRowSpec)
    };

    inline const PropertyMetaInfo Meta_MaterialDataBlockSpec[] =
    {
        { "schema", "schema", "schema", "Block", "结构版本，只接受 1", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataBlockSpec, schema), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataBlockSpec::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Block", "块名（注册表去重 / 诊断）", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataBlockSpec, name), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataBlockSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "target", "target", "target", "Block", "内容行类型（决定行宽与物理布局）", "::hgl::scene::GlobalSSBOType", "hgl::scene::GlobalSSBOType", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataBlockSpec, target), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataBlockSpec::target)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_GlobalSSBOType, &AssetEnumName64_GlobalSSBOType },
        { "rows", "rows", "rows", "Block", "行数据（顺序即池内行序）", "ValueArray<MaterialDataRowSpec>", nullptr, nullptr, PropertyKind::ValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataBlockSpec, rows), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataBlockSpec::rows)), 0u, 0.0, 0.0, 0.0, &Class_MaterialDataRowSpec, PropertyKind::Struct, nullptr, nullptr },
        { "id", "id", "id", "Block", "持久资产身份；旧资产可以为空", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataBlockSpec, id), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataBlockSpec::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialDataBlockSpec =
    {
        "MaterialDataBlockSpec", "", "一个完整的数据块：**同一种**内容行的定长序列。 `target` 只能是四个内容行类型之一（`GetGlobalSSBOTypeStructStride != 0`）； `MaterialData`（组件行）**不在此列**——组件行说的是「引用哪一行内容」， 其中的 `surface_ssbo_id` / `surface_data_index` 是运行期行号，不能写进文件。",
        Meta_MaterialDataBlockSpec, (uint32_t)(sizeof(Meta_MaterialDataBlockSpec) / sizeof(Meta_MaterialDataBlockSpec[0])),
        (uint32_t)sizeof(hgl::scene::MaterialDataBlockSpec), (uint32_t)alignof(hgl::scene::MaterialDataBlockSpec)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::MaterialDataRowSpec *) { return &Class_MaterialDataRowSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::MaterialDataBlockSpec *) { return &Class_MaterialDataBlockSpec; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_MaterialDataRowSpec[] = "33566a45db3a623e43595ffa43d27715";
    inline constexpr char kSchemaFingerprint_MaterialDataBlockSpec[] = "1fec16eccea06088b4c6c68d043264db";
} // namespace hgl::asset::generated
