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
#include <hgl/scene/assets/MaterialDataReferenceSet.h>

namespace hgl::asset::generated
{
    extern const ClassMetaInfo Class_MaterialDataReference;
    extern const ClassMetaInfo Class_MaterialDataReferenceSet;

    inline const PropertyMetaInfo Meta_MaterialDataReference[] =
    {
        { "uri", "uri", "uri", "Default", "", "OSString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataReference, uri), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataReference::uri)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "row", "row", "row", "Default", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataReference, row), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataReference::row)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialDataReference =
    {
        "MaterialDataReference", "", "",
        Meta_MaterialDataReference, (uint32_t)(sizeof(Meta_MaterialDataReference) / sizeof(Meta_MaterialDataReference[0])),
        (uint32_t)sizeof(hgl::scene::MaterialDataReference), (uint32_t)alignof(hgl::scene::MaterialDataReference)
    };

    inline const PropertyMetaInfo Meta_MaterialDataReferenceSet[] =
    {
        { "schema", "schema", "schema", "Default", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataReferenceSet, schema), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataReferenceSet::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "id", "id", "id", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataReferenceSet, id), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataReferenceSet::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "instances", "instances", "instances", "Default", "", "ManagedArray<MaterialDataReference>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::MaterialDataReferenceSet, instances), (uint32_t)sizeof(decltype(hgl::scene::MaterialDataReferenceSet::instances)), 0u, 0.0, 0.0, 0.0, &Class_MaterialDataReference, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_MaterialDataReferenceSet =
    {
        "MaterialDataReferenceSet", "", "",
        Meta_MaterialDataReferenceSet, (uint32_t)(sizeof(Meta_MaterialDataReferenceSet) / sizeof(Meta_MaterialDataReferenceSet[0])),
        (uint32_t)sizeof(hgl::scene::MaterialDataReferenceSet), (uint32_t)alignof(hgl::scene::MaterialDataReferenceSet)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::MaterialDataReference *) { return &Class_MaterialDataReference; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::MaterialDataReferenceSet *) { return &Class_MaterialDataReferenceSet; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_MaterialDataReference[] = "fec1a4c470fbf2dc0ebe0976fcb870c5";
    inline constexpr char kSchemaFingerprint_MaterialDataReferenceSet[] = "c306329ff7613bbda5161a52ac116407";
} // namespace hgl::asset::generated
