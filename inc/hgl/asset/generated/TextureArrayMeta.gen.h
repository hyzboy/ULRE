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
#include <hgl/scene/assets/TextureArrayAssetData.h>

namespace hgl::asset::generated
{
    extern const ClassMetaInfo Class_TextureArraySourceLayer;
    extern const ClassMetaInfo Class_TextureArraySourceData;
    extern const ClassMetaInfo Class_TextureArrayBakedLayer;
    extern const ClassMetaInfo Class_TextureArrayBakedData;

    inline const PropertyMetaInfo Meta_TextureArraySourceLayer[] =
    {
        { "name", "name", "name", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceLayer, name), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceLayer::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "uri", "uri", "uri", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceLayer, uri), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceLayer::uri)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "guid", "guid", "guid", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceLayer, guid), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceLayer::guid)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "content_hash", "content_hash", "content_hash", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceLayer, content_hash), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceLayer::content_hash)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_TextureArraySourceLayer =
    {
        "TextureArraySourceLayer", "", "作者态层：名称与来源由作者维护，GUID/哈希只能由同步工具写入。",
        Meta_TextureArraySourceLayer, (uint32_t)(sizeof(Meta_TextureArraySourceLayer) / sizeof(Meta_TextureArraySourceLayer[0])),
        (uint32_t)sizeof(hgl::scene::TextureArraySourceLayer), (uint32_t)alignof(hgl::scene::TextureArraySourceLayer)
    };

    inline const PropertyMetaInfo Meta_TextureArraySourceData[] =
    {
        { "schema", "schema", "schema", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, schema), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "id", "id", "id", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, id), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, name), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "width", "width", "width", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, width), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::width)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, height), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "format", "format", "format", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, format), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::format)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mipmaps", "mipmaps", "mipmaps", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, mipmaps), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::mipmaps)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mip_policy", "mip_policy", "mip_policy", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, mip_policy), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::mip_policy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "layers", "layers", "layers", "TextureArray", "", "ManagedArray<TextureArraySourceLayer>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArraySourceData, layers), (uint32_t)sizeof(decltype(hgl::scene::TextureArraySourceData::layers)), 0u, 0.0, 0.0, 0.0, &Class_TextureArraySourceLayer, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_TextureArraySourceData =
    {
        "TextureArraySourceData", "", "作者态模式 2。尺寸/格式/mip 是数组契约，不能从首层推断。",
        Meta_TextureArraySourceData, (uint32_t)(sizeof(Meta_TextureArraySourceData) / sizeof(Meta_TextureArraySourceData[0])),
        (uint32_t)sizeof(hgl::scene::TextureArraySourceData), (uint32_t)alignof(hgl::scene::TextureArraySourceData)
    };

    inline const PropertyMetaInfo Meta_TextureArrayBakedLayer[] =
    {
        { "name", "name", "name", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedLayer, name), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedLayer::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "guid", "guid", "guid", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedLayer, guid), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedLayer::guid)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_TextureArrayBakedLayer =
    {
        "TextureArrayBakedLayer", "", "发布态层：只有稳定名称与身份。",
        Meta_TextureArrayBakedLayer, (uint32_t)(sizeof(Meta_TextureArrayBakedLayer) / sizeof(Meta_TextureArrayBakedLayer[0])),
        (uint32_t)sizeof(hgl::scene::TextureArrayBakedLayer), (uint32_t)alignof(hgl::scene::TextureArrayBakedLayer)
    };

    inline const PropertyMetaInfo Meta_TextureArrayBakedData[] =
    {
        { "schema", "schema", "schema", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, schema), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "id", "id", "id", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, id), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, name), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "width", "width", "width", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, width), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::width)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, height), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "format", "format", "format", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, format), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::format)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mipmaps", "mipmaps", "mipmaps", "TextureArray", "", "uint32", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, mipmaps), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::mipmaps)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mip_policy", "mip_policy", "mip_policy", "TextureArray", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, mip_policy), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::mip_policy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "layers", "layers", "layers", "TextureArray", "", "ManagedArray<TextureArrayBakedLayer>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::TextureArrayBakedData, layers), (uint32_t)sizeof(decltype(hgl::scene::TextureArrayBakedData::layers)), 0u, 0.0, 0.0, 0.0, &Class_TextureArrayBakedLayer, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_TextureArrayBakedData =
    {
        "TextureArrayBakedData", "", "发布态模式 2。不得包含作者路径、文件名或内容哈希。",
        Meta_TextureArrayBakedData, (uint32_t)(sizeof(Meta_TextureArrayBakedData) / sizeof(Meta_TextureArrayBakedData[0])),
        (uint32_t)sizeof(hgl::scene::TextureArrayBakedData), (uint32_t)alignof(hgl::scene::TextureArrayBakedData)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::TextureArraySourceLayer *) { return &Class_TextureArraySourceLayer; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::TextureArraySourceData *) { return &Class_TextureArraySourceData; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::TextureArrayBakedLayer *) { return &Class_TextureArrayBakedLayer; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::TextureArrayBakedData *) { return &Class_TextureArrayBakedData; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_TextureArraySourceLayer[] = "5543642551aa8c211d88ef560c66c4c6";
    inline constexpr char kSchemaFingerprint_TextureArraySourceData[] = "b918c34944bdf61ee375d01c70a2c964";
    inline constexpr char kSchemaFingerprint_TextureArrayBakedLayer[] = "db2c46edf6bca408556f52009d12870d";
    inline constexpr char kSchemaFingerprint_TextureArrayBakedData[] = "b0616055e4957cb3b50677c1750948fa";
} // namespace hgl::asset::generated
