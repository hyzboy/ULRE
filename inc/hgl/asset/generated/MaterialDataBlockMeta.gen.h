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
#include <hgl/mtl/MaterialDataBlockSpec.h>
#include <hgl/mtl/MaterialDataBlockSpec.h>

namespace hgl::asset::generated
{
    inline const char *AssetEnumName64_MaterialDataBlockTarget(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::mtl::MaterialDataBlockTarget>(v)); }

    inline bool AssetEnumParse64_MaterialDataBlockTarget(const char *s, int64_t &out)
    {
        hgl::mtl::MaterialDataBlockTarget tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    extern const ClassMetaInfo Class_MaterialDataRowSpec;
    extern const ClassMetaInfo Class_MaterialDataBlockSpec;

    inline const PropertyMetaInfo Meta_MaterialDataRowSpec[] =
    {
        { "base_color", "base_color", "base_color", "PBR", "基础颜色", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, base_color), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::base_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "metallic", "metallic", "metallic", "PBR", "金属度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, metallic), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::metallic)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "roughness", "roughness", "roughness", "PBR", "粗糙度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, roughness), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "normal_scale", "normal_scale", "normal_scale", "PBR", "法线强度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, normal_scale), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::normal_scale)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "fresnel", "fresnel", "fresnel", "PBR", "菲涅尔", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, fresnel), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::fresnel)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "color", "color", "color", "Emissive", "自发光颜色", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, color), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "trans_color", "trans_color", "trans_color", "Transmission", "透射色（Scene 打包时编码为 unorm4x8）", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, trans_color), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::trans_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "clearcoat", "clearcoat", "clearcoat", "PBRAdvanced", "清漆强度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, clearcoat), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::clearcoat)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "clearcoat_roughness", "clearcoat_roughness", "clearcoat_roughness", "PBRAdvanced", "清漆层粗糙度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, clearcoat_roughness), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::clearcoat_roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sheen_color", "sheen_color", "sheen_color", "PBRAdvanced", "绒毛色（Scene 打包时编码为 unorm4x8，默认全 0 禁用）", "Color4f", nullptr, nullptr, PropertyKind::Vector4f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, sheen_color), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::sheen_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "sheen_roughness", "sheen_roughness", "sheen_roughness", "PBRAdvanced", "绒毛粗糙度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, sheen_roughness), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::sheen_roughness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "anisotropy", "anisotropy", "anisotropy", "PBRAdvanced", "各向异性强度", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, anisotropy), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::anisotropy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "subsurface_power", "subsurface_power", "subsurface_power", "PBRAdvanced", "次表面 wrap 权重（0 = 关闭）", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, subsurface_power), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::subsurface_power)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "thickness", "thickness", "thickness", "PBRAdvanced", "厚度（背光穿透衰减）", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataRowSpec, thickness), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataRowSpec::thickness)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialDataRowSpec =
    {
        "MaterialDataRowSpec", "", "一行材质数据的**授权形态**（四种内容行的并集）。 缺省值与 `PBRSurfaceRow` / `EmissiveSurfaceRow` / `TransmissionSurfaceRow` / `PBRAdvancedSurfaceRow` 的类内缺省值保持一致：文件里不写的键，落到 GPU 上 必须与 C++ 直接构造该行得到的字节完全相同。",
        Meta_MaterialDataRowSpec, (uint32_t)(sizeof(Meta_MaterialDataRowSpec) / sizeof(Meta_MaterialDataRowSpec[0])),
        (uint32_t)sizeof(hgl::mtl::MaterialDataRowSpec), (uint32_t)alignof(hgl::mtl::MaterialDataRowSpec)
    };

    inline const PropertyMetaInfo Meta_MaterialDataBlockSpec[] =
    {
        { "schema", "schema", "schema", "Block", "结构版本，只接受 1", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataBlockSpec, schema), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataBlockSpec::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Block", "块名（注册表去重 / 诊断）", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataBlockSpec, name), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataBlockSpec::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "target", "target", "target", "Block", "逻辑内容目标（决定哪些字段有意义）", "MaterialDataBlockTarget", "hgl::mtl::MaterialDataBlockTarget", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataBlockSpec, target), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataBlockSpec::target)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_MaterialDataBlockTarget, &AssetEnumName64_MaterialDataBlockTarget },
        { "rows", "rows", "rows", "Block", "行数据（顺序即文件内行序）", "ValueArray<MaterialDataRowSpec>", nullptr, nullptr, PropertyKind::ValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataBlockSpec, rows), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataBlockSpec::rows)), 0u, 0.0, 0.0, 0.0, &Class_MaterialDataRowSpec, PropertyKind::Struct, nullptr, nullptr },
        { "id", "id", "id", "Block", "持久资产身份；旧资产可以为空", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::mtl::MaterialDataBlockSpec, id), (uint32_t)sizeof(decltype(hgl::mtl::MaterialDataBlockSpec::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialDataBlockSpec =
    {
        "MaterialDataBlockSpec", "", "一个完整的数据块：**同一种**逻辑内容行的定长序列。 `target` 只能是四个逻辑内容目标之一；运行期池、行号、`GlobalSSBOBinding`、 物理行宽/字节打包均不属于本描述。",
        Meta_MaterialDataBlockSpec, (uint32_t)(sizeof(Meta_MaterialDataBlockSpec) / sizeof(Meta_MaterialDataBlockSpec[0])),
        (uint32_t)sizeof(hgl::mtl::MaterialDataBlockSpec), (uint32_t)alignof(hgl::mtl::MaterialDataBlockSpec)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::MaterialDataRowSpec *) { return &Class_MaterialDataRowSpec; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::mtl::MaterialDataBlockSpec *) { return &Class_MaterialDataBlockSpec; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_MaterialDataRowSpec[] = "57a47ecd78be42811670427f59d1b71e";
    inline constexpr char kSchemaFingerprint_MaterialDataBlockSpec[] = "bb06948d36e365b84f775fb5fee7ada7";
} // namespace hgl::asset::generated
