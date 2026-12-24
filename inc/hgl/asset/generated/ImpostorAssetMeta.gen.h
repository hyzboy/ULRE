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
#include <hgl/scene/impostor/ImpostorAssetData.h>
#include <hgl/scene/impostor/ImpostorTypes.h>

namespace hgl::asset::generated
{
    inline const char *AssetEnumName64_ImpostorChannel(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::impostor::ImpostorChannel>(v)); }

    inline bool AssetEnumParse64_ImpostorChannel(const char *s, int64_t &out)
    {
        hgl::scene::impostor::ImpostorChannel tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_ImpostorStorageKind(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::impostor::ImpostorStorageKind>(v)); }

    inline bool AssetEnumParse64_ImpostorStorageKind(const char *s, int64_t &out)
    {
        hgl::scene::impostor::ImpostorStorageKind tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_ImpostorMaterialMode(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::impostor::ImpostorMaterialMode>(v)); }

    inline bool AssetEnumParse64_ImpostorMaterialMode(const char *s, int64_t &out)
    {
        hgl::scene::impostor::ImpostorMaterialMode tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_ImpostorDepthEncoding(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::impostor::ImpostorDepthEncoding>(v)); }

    inline bool AssetEnumParse64_ImpostorDepthEncoding(const char *s, int64_t &out)
    {
        hgl::scene::impostor::ImpostorDepthEncoding tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_ImpostorViewDistribution(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::impostor::ImpostorViewDistribution>(v)); }

    inline bool AssetEnumParse64_ImpostorViewDistribution(const char *s, int64_t &out)
    {
        hgl::scene::impostor::ImpostorViewDistribution tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    inline const char *AssetEnumName64_ImpostorMaterialPolicy(const int64_t v)
    { return hgl::serialize::EnumNameOf(static_cast<hgl::scene::impostor::ImpostorMaterialPolicy>(v)); }

    inline bool AssetEnumParse64_ImpostorMaterialPolicy(const char *s, int64_t &out)
    {
        hgl::scene::impostor::ImpostorMaterialPolicy tmp{};
        if (!hgl::serialize::EnumParse(s, tmp)) return false;
        out = static_cast<int64_t>(tmp);
        return true;
    }

    extern const ClassMetaInfo Class_ImpostorSourceDependency;
    extern const ClassMetaInfo Class_ImpostorSourceLayerRef;
    extern const ClassMetaInfo Class_ImpostorSourceChannel;
    extern const ClassMetaInfo Class_ImpostorViewRecord;
    extern const ClassMetaInfo Class_ImpostorSourceData;
    extern const ClassMetaInfo Class_ImpostorBakedLayerRef;
    extern const ClassMetaInfo Class_ImpostorBakedChannel;
    extern const ClassMetaInfo Class_ImpostorBakedData;

    inline const PropertyMetaInfo Meta_ImpostorSourceDependency[] =
    {
        { "kind", "kind", "kind", "Impostor", "model / material_recipe / material_data / texture", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceDependency, kind), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceDependency::kind)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "uri", "uri", "uri", "Impostor", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceDependency, uri), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceDependency::uri)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "guid", "guid", "guid", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceDependency, guid), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceDependency::guid)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "content_hash", "content_hash", "content_hash", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceDependency, content_hash), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceDependency::content_hash)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorSourceDependency =
    {
        "ImpostorSourceDependency", "", "作者态源依赖（模型、材质配方、材质数据或纹理）；GUID/哈希由同步工具维护。",
        Meta_ImpostorSourceDependency, (uint32_t)(sizeof(Meta_ImpostorSourceDependency) / sizeof(Meta_ImpostorSourceDependency[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorSourceDependency), (uint32_t)alignof(hgl::scene::impostor::ImpostorSourceDependency)
    };

    inline const PropertyMetaInfo Meta_ImpostorSourceLayerRef[] =
    {
        { "guid", "guid", "guid", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceLayerRef, guid), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceLayerRef::guid)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "content_hash", "content_hash", "content_hash", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceLayerRef, content_hash), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceLayerRef::content_hash)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorSourceLayerRef =
    {
        "ImpostorSourceLayerRef", "", "",
        Meta_ImpostorSourceLayerRef, (uint32_t)(sizeof(Meta_ImpostorSourceLayerRef) / sizeof(Meta_ImpostorSourceLayerRef[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorSourceLayerRef), (uint32_t)alignof(hgl::scene::impostor::ImpostorSourceLayerRef)
    };

    inline const PropertyMetaInfo Meta_ImpostorSourceChannel[] =
    {
        { "channel", "channel", "channel", "Impostor", "", "ImpostorChannel", "hgl::scene::impostor::ImpostorChannel", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, channel), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::channel)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorChannel, &AssetEnumName64_ImpostorChannel },
        { "storage", "storage", "storage", "Impostor", "", "ImpostorStorageKind", "hgl::scene::impostor::ImpostorStorageKind", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, storage), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::storage)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorStorageKind, &AssetEnumName64_ImpostorStorageKind },
        { "array_uri", "array_uri", "array_uri", "Impostor", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, array_uri), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::array_uri)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "atlas_columns", "atlas_columns", "atlas_columns", "Impostor", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, atlas_columns), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::atlas_columns)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "atlas_rows", "atlas_rows", "atlas_rows", "Impostor", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, atlas_rows), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::atlas_rows)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "array_guid", "array_guid", "array_guid", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, array_guid), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::array_guid)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "format", "format", "format", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, format), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::format)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "width", "width", "width", "Generated", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, width), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::width)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "Generated", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, height), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mipmaps", "mipmaps", "mipmaps", "Generated", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, mipmaps), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::mipmaps)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mip_policy", "mip_policy", "mip_policy", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, mip_policy), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::mip_policy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "layer_count", "layer_count", "layer_count", "Generated", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, layer_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::layer_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "content_hash", "content_hash", "content_hash", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, content_hash), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::content_hash)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "layers", "layers", "layers", "Generated", "", "ManagedArray<ImpostorSourceLayerRef>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceChannel, layers), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceChannel::layers)), 0u, 0.0, 0.0, 0.0, &Class_ImpostorSourceLayerRef, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorSourceChannel =
    {
        "ImpostorSourceChannel", "", "作者态通道：array_uri 由作者维护，其余为同步工具写入的纹理数组契约快照。",
        Meta_ImpostorSourceChannel, (uint32_t)(sizeof(Meta_ImpostorSourceChannel) / sizeof(Meta_ImpostorSourceChannel[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorSourceChannel), (uint32_t)alignof(hgl::scene::impostor::ImpostorSourceChannel)
    };

    inline const PropertyMetaInfo Meta_ImpostorViewRecord[] =
    {
        { "layer", "layer", "layer", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, layer), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::layer)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "azimuth_index", "azimuth_index", "azimuth_index", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, azimuth_index), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::azimuth_index)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "elevation_index", "elevation_index", "elevation_index", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, elevation_index), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::elevation_index)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "pole", "pole", "pole", "Default", "", "bool", nullptr, nullptr, PropertyKind::Bool, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, pole), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::pole)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "azimuth_rad", "azimuth_rad", "azimuth_rad", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, azimuth_rad), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::azimuth_rad)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "elevation_rad", "elevation_rad", "elevation_rad", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, elevation_rad), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::elevation_rad)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "direction", "direction", "direction", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, direction), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::direction)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "right", "right", "right", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, right), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::right)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "up", "up", "up", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, up), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::up)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "center", "center", "center", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, center), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::center)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "half_extent", "half_extent", "half_extent", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, half_extent), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::half_extent)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "depth_min", "depth_min", "depth_min", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, depth_min), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::depth_min)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "depth_max", "depth_max", "depth_max", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorViewRecord, depth_max), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorViewRecord::depth_max)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorViewRecord =
    {
        "ImpostorViewRecord", "", "每个视角的确定性记录；GUID/顺序与通道数组中同layer层对应。",
        Meta_ImpostorViewRecord, (uint32_t)(sizeof(Meta_ImpostorViewRecord) / sizeof(Meta_ImpostorViewRecord[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorViewRecord), (uint32_t)alignof(hgl::scene::impostor::ImpostorViewRecord)
    };

    inline const PropertyMetaInfo Meta_ImpostorSourceData[] =
    {
        { "schema", "schema", "schema", "Impostor", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, schema), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "id", "id", "id", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, id), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Impostor", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, name), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mode", "mode", "mode", "Impostor", "", "ImpostorMaterialMode", "hgl::scene::impostor::ImpostorMaterialMode", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, mode), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::mode)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorMaterialMode, &AssetEnumName64_ImpostorMaterialMode },
        { "depth", "depth", "depth", "Impostor", "", "ImpostorDepthEncoding", "hgl::scene::impostor::ImpostorDepthEncoding", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, depth), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::depth)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorDepthEncoding, &AssetEnumName64_ImpostorDepthEncoding },
        { "view_distribution", "view_distribution", "view_distribution", "Impostor", "", "ImpostorViewDistribution", "hgl::scene::impostor::ImpostorViewDistribution", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, view_distribution), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::view_distribution)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorViewDistribution, &AssetEnumName64_ImpostorViewDistribution },
        { "azimuth_count", "azimuth_count", "azimuth_count", "Impostor", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, azimuth_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::azimuth_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "elevation_count", "elevation_count", "elevation_count", "Impostor", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, elevation_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::elevation_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "base_elevation_deg", "base_elevation_deg", "base_elevation_deg", "Impostor", "", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, base_elevation_deg), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::base_elevation_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "min_elevation_deg", "min_elevation_deg", "min_elevation_deg", "Impostor", "", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, min_elevation_deg), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::min_elevation_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "max_elevation_deg", "max_elevation_deg", "max_elevation_deg", "Impostor", "", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, max_elevation_deg), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::max_elevation_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "ring_count", "ring_count", "ring_count", "Generated", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, ring_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::ring_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "width", "width", "width", "Impostor", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, width), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::width)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "Impostor", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, height), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "alpha_cutoff", "alpha_cutoff", "alpha_cutoff", "Impostor", "", "float", nullptr, nullptr, PropertyKind::Float, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, alpha_cutoff), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::alpha_cutoff)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "material_policy", "material_policy", "material_policy", "Impostor", "", "ImpostorMaterialPolicy", "hgl::scene::impostor::ImpostorMaterialPolicy", nullptr, PropertyKind::Enum, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, material_policy), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::material_policy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorMaterialPolicy, &AssetEnumName64_ImpostorMaterialPolicy },
        { "unit", "unit", "unit", "Impostor", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, unit), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::unit)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "anchor", "anchor", "anchor", "Impostor", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, anchor), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::anchor)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "light_direction", "light_direction", "light_direction", "Impostor", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, light_direction), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::light_direction)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "light_color", "light_color", "light_color", "Impostor", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, light_color), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::light_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "ambient_color", "ambient_color", "ambient_color", "Impostor", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, ambient_color), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::ambient_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "bounds_min", "bounds_min", "bounds_min", "Impostor", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, bounds_min), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::bounds_min)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "bounds_max", "bounds_max", "bounds_max", "Impostor", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, bounds_max), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::bounds_max)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "content_hash", "content_hash", "content_hash", "Generated", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_ReadOnly | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, content_hash), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::content_hash)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "dependencies", "dependencies", "dependencies", "Impostor", "", "ManagedArray<ImpostorSourceDependency>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, dependencies), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::dependencies)), 0u, 0.0, 0.0, 0.0, &Class_ImpostorSourceDependency, PropertyKind::Struct, nullptr, nullptr },
        { "views", "views", "views", "Impostor", "", "ValueArray<ImpostorViewRecord>", nullptr, nullptr, PropertyKind::ValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, views), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::views)), 0u, 0.0, 0.0, 0.0, &Class_ImpostorViewRecord, PropertyKind::Struct, nullptr, nullptr },
        { "channels", "channels", "channels", "Impostor", "", "ManagedArray<ImpostorSourceChannel>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_EditAnywhere | PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorSourceData, channels), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorSourceData::channels)), 0u, 0.0, 0.0, 0.0, &Class_ImpostorSourceChannel, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorSourceData =
    {
        "ImpostorSourceData", "", "作者态 `.impostor.toml`。工具字段由 AssetBakeTool --sync-impostor 维护。",
        Meta_ImpostorSourceData, (uint32_t)(sizeof(Meta_ImpostorSourceData) / sizeof(Meta_ImpostorSourceData[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorSourceData), (uint32_t)alignof(hgl::scene::impostor::ImpostorSourceData)
    };

    inline const PropertyMetaInfo Meta_ImpostorBakedLayerRef[] =
    {
        { "guid", "guid", "guid", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedLayerRef, guid), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedLayerRef::guid)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorBakedLayerRef =
    {
        "ImpostorBakedLayerRef", "", "",
        Meta_ImpostorBakedLayerRef, (uint32_t)(sizeof(Meta_ImpostorBakedLayerRef) / sizeof(Meta_ImpostorBakedLayerRef[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorBakedLayerRef), (uint32_t)alignof(hgl::scene::impostor::ImpostorBakedLayerRef)
    };

    inline const PropertyMetaInfo Meta_ImpostorBakedChannel[] =
    {
        { "channel", "channel", "channel", "Default", "", "ImpostorChannel", "hgl::scene::impostor::ImpostorChannel", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, channel), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::channel)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorChannel, &AssetEnumName64_ImpostorChannel },
        { "storage", "storage", "storage", "Default", "", "ImpostorStorageKind", "hgl::scene::impostor::ImpostorStorageKind", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, storage), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::storage)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorStorageKind, &AssetEnumName64_ImpostorStorageKind },
        { "atlas_columns", "atlas_columns", "atlas_columns", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, atlas_columns), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::atlas_columns)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "atlas_rows", "atlas_rows", "atlas_rows", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, atlas_rows), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::atlas_rows)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "array_guid", "array_guid", "array_guid", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, array_guid), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::array_guid)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "format", "format", "format", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, format), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::format)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "width", "width", "width", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, width), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::width)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, height), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mipmaps", "mipmaps", "mipmaps", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, mipmaps), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::mipmaps)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mip_policy", "mip_policy", "mip_policy", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, mip_policy), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::mip_policy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "semantic", "semantic", "semantic", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, semantic), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::semantic)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "color_space", "color_space", "color_space", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, color_space), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::color_space)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "encoding", "encoding", "encoding", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, encoding), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::encoding)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "layer_count", "layer_count", "layer_count", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, layer_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::layer_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "layers", "layers", "layers", "Default", "", "ManagedArray<ImpostorBakedLayerRef>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedChannel, layers), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedChannel::layers)), 0u, 0.0, 0.0, 0.0, &Class_ImpostorBakedLayerRef, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorBakedChannel =
    {
        "ImpostorBakedChannel", "", "",
        Meta_ImpostorBakedChannel, (uint32_t)(sizeof(Meta_ImpostorBakedChannel) / sizeof(Meta_ImpostorBakedChannel[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorBakedChannel), (uint32_t)alignof(hgl::scene::impostor::ImpostorBakedChannel)
    };

    inline const PropertyMetaInfo Meta_ImpostorBakedData[] =
    {
        { "schema", "schema", "schema", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, schema), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::schema)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "id", "id", "id", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, id), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::id)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "name", "name", "name", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, name), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::name)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "mode", "mode", "mode", "Default", "", "ImpostorMaterialMode", "hgl::scene::impostor::ImpostorMaterialMode", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, mode), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::mode)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorMaterialMode, &AssetEnumName64_ImpostorMaterialMode },
        { "depth", "depth", "depth", "Default", "", "ImpostorDepthEncoding", "hgl::scene::impostor::ImpostorDepthEncoding", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, depth), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::depth)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorDepthEncoding, &AssetEnumName64_ImpostorDepthEncoding },
        { "view_distribution", "view_distribution", "view_distribution", "Default", "", "ImpostorViewDistribution", "hgl::scene::impostor::ImpostorViewDistribution", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, view_distribution), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::view_distribution)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorViewDistribution, &AssetEnumName64_ImpostorViewDistribution },
        { "azimuth_count", "azimuth_count", "azimuth_count", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, azimuth_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::azimuth_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "elevation_count", "elevation_count", "elevation_count", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, elevation_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::elevation_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "base_elevation_deg", "base_elevation_deg", "base_elevation_deg", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, base_elevation_deg), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::base_elevation_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "min_elevation_deg", "min_elevation_deg", "min_elevation_deg", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, min_elevation_deg), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::min_elevation_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "max_elevation_deg", "max_elevation_deg", "max_elevation_deg", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, max_elevation_deg), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::max_elevation_deg)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "ring_count", "ring_count", "ring_count", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, ring_count), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::ring_count)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "width", "width", "width", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, width), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::width)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "height", "height", "height", "Default", "", "uint32_t", nullptr, nullptr, PropertyKind::UInt32, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, height), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::height)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "alpha_cutoff", "alpha_cutoff", "alpha_cutoff", "Default", "", "float", nullptr, nullptr, PropertyKind::Float, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, alpha_cutoff), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::alpha_cutoff)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "material_policy", "material_policy", "material_policy", "Default", "", "ImpostorMaterialPolicy", "hgl::scene::impostor::ImpostorMaterialPolicy", nullptr, PropertyKind::Enum, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, material_policy), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::material_policy)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, &AssetEnumParse64_ImpostorMaterialPolicy, &AssetEnumName64_ImpostorMaterialPolicy },
        { "unit", "unit", "unit", "Default", "", "AnsiString", nullptr, nullptr, PropertyKind::String, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, unit), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::unit)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "anchor", "anchor", "anchor", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, anchor), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::anchor)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "light_direction", "light_direction", "light_direction", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, light_direction), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::light_direction)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "light_color", "light_color", "light_color", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, light_color), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::light_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "ambient_color", "ambient_color", "ambient_color", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, ambient_color), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::ambient_color)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "bounds_min", "bounds_min", "bounds_min", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, bounds_min), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::bounds_min)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "bounds_max", "bounds_max", "bounds_max", "Default", "", "hgl::math::Vector3f", nullptr, nullptr, PropertyKind::Vector3f, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, bounds_max), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::bounds_max)), 0u, 0.0, 0.0, 0.0, nullptr, PropertyKind::None, nullptr, nullptr },
        { "views", "views", "views", "Default", "", "ValueArray<ImpostorViewRecord>", nullptr, nullptr, PropertyKind::ValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, views), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::views)), 0u, 0.0, 0.0, 0.0, &Class_ImpostorViewRecord, PropertyKind::Struct, nullptr, nullptr },
        { "channels", "channels", "channels", "Default", "", "ManagedArray<ImpostorBakedChannel>", nullptr, nullptr, PropertyKind::NonTrivialValueArray, PF_Serialized | PF_SerializedToml | PF_SerializedFlatBuffers, (uint32_t)offsetof(hgl::scene::impostor::ImpostorBakedData, channels), (uint32_t)sizeof(decltype(hgl::scene::impostor::ImpostorBakedData::channels)), 0u, 0.0, 0.0, 0.0, &Class_ImpostorBakedChannel, PropertyKind::Struct, nullptr, nullptr },
    };

    inline const ClassMetaInfo Class_ImpostorBakedData =
    {
        "ImpostorBakedData", "", "发布态 `.imp.fb`：不保存作者路径、URI、内容哈希或原始层名。",
        Meta_ImpostorBakedData, (uint32_t)(sizeof(Meta_ImpostorBakedData) / sizeof(Meta_ImpostorBakedData[0])),
        (uint32_t)sizeof(hgl::scene::impostor::ImpostorBakedData), (uint32_t)alignof(hgl::scene::impostor::ImpostorBakedData)
    };

    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorSourceDependency *) { return &Class_ImpostorSourceDependency; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorSourceLayerRef *) { return &Class_ImpostorSourceLayerRef; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorSourceChannel *) { return &Class_ImpostorSourceChannel; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorViewRecord *) { return &Class_ImpostorViewRecord; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorSourceData *) { return &Class_ImpostorSourceData; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorBakedLayerRef *) { return &Class_ImpostorBakedLayerRef; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorBakedChannel *) { return &Class_ImpostorBakedChannel; }
    inline const ClassMetaInfo *GetClassMeta(const hgl::scene::impostor::ImpostorBakedData *) { return &Class_ImpostorBakedData; }

    // 序列化契约指纹：字段/类型/旗标/默认值声明变化时改变，供离线工具判断是否需要重烘。
    inline constexpr char kSchemaFingerprint_ImpostorSourceDependency[] = "4eab911223ebecb86ec20747c9385447";
    inline constexpr char kSchemaFingerprint_ImpostorSourceLayerRef[] = "14f1f90a08b546ed9ae067bb51817d0a";
    inline constexpr char kSchemaFingerprint_ImpostorSourceChannel[] = "363deee9bdaab5044cba8fa8f9e1797f";
    inline constexpr char kSchemaFingerprint_ImpostorViewRecord[] = "98d62615e48e93d901d2fa49d48aa02f";
    inline constexpr char kSchemaFingerprint_ImpostorSourceData[] = "b2b895a48573dc5d909834e26d30f92e";
    inline constexpr char kSchemaFingerprint_ImpostorBakedLayerRef[] = "dee7bab98f5ac2330af8be15b3d74283";
    inline constexpr char kSchemaFingerprint_ImpostorBakedChannel[] = "aa06b35a4e01a7f7cc69ffa023bb84bc";
    inline constexpr char kSchemaFingerprint_ImpostorBakedData[] = "f265e0e5126f0580ee86e0697833be50";
} // namespace hgl::asset::generated
