#pragma once

#include<hgl/asset/AssetAnnotation.h>
#include<hgl/math/VectorTypes.h>
#include<hgl/scene/impostor/ImpostorTypes.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::impostor
{
    inline constexpr uint32_t kImpostorAssetSchema = 3u;
    inline constexpr uint32_t kImpostorAssetLegacySchema = 1u;
    inline constexpr char kImpostorAssetFileIdentifier[] = "IMPF";
    inline constexpr uint16_t kImpostorAssetSchemaVOffset = 4u;
    inline constexpr os_char kImpostorAssetSourceExtension[] = OS_TEXT(".impostor.toml");
    inline constexpr os_char kImpostorAssetBakedExtension[] = OS_TEXT(".imp.fb");

    /// 作者态源依赖（模型、材质配方、材质数据或纹理）；GUID/哈希由同步工具维护。
    struct HGL_ASSET_STRUCT ImpostorSourceDependency
    {
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        AnsiString kind;            ///<model / material_recipe / material_data / texture
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        AnsiString uri;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString guid;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString content_hash;
    };

    struct HGL_ASSET_STRUCT ImpostorSourceLayerRef
    {
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString guid;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString content_hash;
    };

    /// 作者态通道：array_uri 由作者维护，其余为同步工具写入的纹理数组契约快照。
    struct HGL_ASSET_STRUCT ImpostorSourceChannel
    {
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ImpostorChannel channel = ImpostorChannel::ShadedColor;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ImpostorStorageKind storage = ImpostorStorageKind::TextureArray;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        AnsiString array_uri;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        uint32_t atlas_columns = 0u;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        uint32_t atlas_rows = 0u;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString array_guid;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString format;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        uint32_t width = 0u;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        uint32_t height = 0u;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        uint32_t mipmaps = 0u;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString mip_policy;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        uint32_t layer_count = 0u;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString content_hash;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        ManagedArray<ImpostorSourceLayerRef> layers;
    };

    /// 每个视角的确定性记录；GUID/顺序与通道数组中同layer层对应。
    struct HGL_ASSET_STRUCT ImpostorViewRecord
    {
        uint32_t layer = 0u;
        uint32_t azimuth_index = 0u;
        uint32_t elevation_index = 0u;
        bool pole = false;
        float azimuth_rad = 0.0f;
        float elevation_rad = 0.0f;
        hgl::math::Vector3f direction = { 0.0f, 1.0f, 0.0f };
        hgl::math::Vector3f right = { 1.0f, 0.0f, 0.0f };
        hgl::math::Vector3f up = { 0.0f, 0.0f, 1.0f };
        hgl::math::Vector3f center = { 0.0f, 0.0f, 0.0f };
        float half_extent = 0.0f;
        float depth_min = 0.0f;
        float depth_max = 0.0f;
    };

    /// 作者态 `.impostor.toml`。工具字段由 AssetBakeTool --sync-impostor 维护。
    struct HGL_ASSET_STRUCT ImpostorSourceData
    {
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        uint32_t schema = kImpostorAssetSchema;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString id;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        AnsiString name;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ImpostorMaterialMode mode = ImpostorMaterialMode::PBRSurface;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ImpostorDepthEncoding depth = ImpostorDepthEncoding::None;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ImpostorViewDistribution view_distribution = ImpostorViewDistribution::UpperHemisphere;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        uint32_t azimuth_count = 8u;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        uint32_t elevation_count = 4u;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        float base_elevation_deg = 0.0f;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        float min_elevation_deg = 0.0f;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        float max_elevation_deg = 0.0f;
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        uint32_t ring_count = 0u;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        uint32_t width = 256u;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        uint32_t height = 256u;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        float alpha_cutoff = 0.5f;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ImpostorMaterialPolicy material_policy = ImpostorMaterialPolicy::Strict;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        AnsiString unit = "meter";
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        hgl::math::Vector3f anchor = { 0.0f, 0.0f, 0.0f };
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        hgl::math::Vector3f light_direction = { 0.2f, 0.7f, 0.68f };
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        hgl::math::Vector3f light_color = { 1.0f, 0.98f, 0.94f };
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        hgl::math::Vector3f ambient_color = { 0.22f, 0.24f, 0.28f };
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        hgl::math::Vector3f bounds_min = { -0.5f, -0.5f, -0.5f };
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        hgl::math::Vector3f bounds_max = { 0.5f, 0.5f, 0.5f };
        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString content_hash;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ManagedArray<ImpostorSourceDependency> dependencies;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ValueArray<ImpostorViewRecord> views;
        HGL_PROPERTY(EditAnywhere, Category = "Impostor")
        ManagedArray<ImpostorSourceChannel> channels;
    };

    struct HGL_ASSET_STRUCT ImpostorBakedLayerRef
    {
        AnsiString guid;
    };

    struct HGL_ASSET_STRUCT ImpostorBakedChannel
    {
        ImpostorChannel channel = ImpostorChannel::ShadedColor;
        ImpostorStorageKind storage = ImpostorStorageKind::TextureArray;
        uint32_t atlas_columns = 0u;
        uint32_t atlas_rows = 0u;
        AnsiString array_guid;
        AnsiString format;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t mipmaps = 0u;
        AnsiString mip_policy;
        AnsiString semantic;
        AnsiString color_space;
        AnsiString encoding;
        uint32_t layer_count = 0u;
        ManagedArray<ImpostorBakedLayerRef> layers;
    };

    /// 发布态 `.imp.fb`：不保存作者路径、URI、内容哈希或原始层名。
    struct HGL_ASSET_STRUCT ImpostorBakedData
    {
        uint32_t schema = kImpostorAssetSchema;
        AnsiString id;
        AnsiString name;
        ImpostorMaterialMode mode = ImpostorMaterialMode::PBRSurface;
        ImpostorDepthEncoding depth = ImpostorDepthEncoding::None;
        ImpostorViewDistribution view_distribution = ImpostorViewDistribution::UpperHemisphere;
        uint32_t azimuth_count = 0u;
        uint32_t elevation_count = 0u;
        float base_elevation_deg = 0.0f;
        float min_elevation_deg = 0.0f;
        float max_elevation_deg = 0.0f;
        uint32_t ring_count = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        float alpha_cutoff = 0.0f;
        ImpostorMaterialPolicy material_policy = ImpostorMaterialPolicy::Strict;
        AnsiString unit;
        hgl::math::Vector3f anchor = {};
        hgl::math::Vector3f light_direction = {};
        hgl::math::Vector3f light_color = {};
        hgl::math::Vector3f ambient_color = {};
        hgl::math::Vector3f bounds_min = {};
        hgl::math::Vector3f bounds_max = {};
        ValueArray<ImpostorViewRecord> views;
        ManagedArray<ImpostorBakedChannel> channels;
    };
}
