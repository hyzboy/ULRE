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
#include <hgl/scene/assets/MaterialTextureConfiguration.h>

namespace hgl::asset::generated
{
    extern const ClassMetaInfo Class_MaterialTextureAssetReference;
    extern const ClassMetaInfo Class_MaterialTextureConfiguration;

    inline const PropertyMetaInfo Meta_MaterialTextureAssetReference[] =
    {
        { "uri", "uri", "uri", "Default", "", "OSString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialTextureAssetReference, uri), (uint32_t)sizeof(decltype(hgl::scene::MaterialTextureAssetReference::uri)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "array_layer", "array_layer", "array_layer", "Default", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialTextureAssetReference, array_layer), (uint32_t)sizeof(decltype(hgl::scene::MaterialTextureAssetReference::array_layer)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "auto_mipmaps", "auto_mipmaps", "auto_mipmaps", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialTextureAssetReference, auto_mipmaps), (uint32_t)sizeof(decltype(hgl::scene::MaterialTextureAssetReference::auto_mipmaps)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialTextureAssetReference =
    {
        "MaterialTextureAssetReference", "", "",
        Meta_MaterialTextureAssetReference, (uint32_t)(sizeof(Meta_MaterialTextureAssetReference) / sizeof(Meta_MaterialTextureAssetReference[0])),
        (uint32_t)sizeof(hgl::scene::MaterialTextureAssetReference), (uint32_t)alignof(hgl::scene::MaterialTextureAssetReference)
    };

    inline const PropertyMetaInfo Meta_MaterialTextureConfiguration[] =
    {
        { "schema", "schema", "schema", "Default", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialTextureConfiguration, schema), (uint32_t)sizeof(decltype(hgl::scene::MaterialTextureConfiguration::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "id", "id", "id", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialTextureConfiguration, id), (uint32_t)sizeof(decltype(hgl::scene::MaterialTextureConfiguration::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "textures", "textures", "textures", "Default", "", "ManagedArray<MaterialTextureAssetReference>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialTextureConfiguration, textures), (uint32_t)sizeof(decltype(hgl::scene::MaterialTextureConfiguration::textures)), 0u, 0.0, 0.0, 0.0, &Class_MaterialTextureAssetReference, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialTextureConfiguration =
    {
        "MaterialTextureConfiguration", "", "",
        Meta_MaterialTextureConfiguration, (uint32_t)(sizeof(Meta_MaterialTextureConfiguration) / sizeof(Meta_MaterialTextureConfiguration[0])),
        (uint32_t)sizeof(hgl::scene::MaterialTextureConfiguration), (uint32_t)alignof(hgl::scene::MaterialTextureConfiguration)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::MaterialTextureAssetReference *) { return &Class_MaterialTextureAssetReference; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::MaterialTextureConfiguration *) { return &Class_MaterialTextureConfiguration; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_MaterialTextureAssetReference[] = "351c0125127a1d3120ed3e8639e325f7";
    inline constexpr char kSchemaFingerprint_MaterialTextureConfiguration[] = "9f2363235e46cf1d82c4902f16bb13a4";
} // namespace hgl::asset::generated
