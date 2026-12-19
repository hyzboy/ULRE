// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/AssetGen/asset_gen.py 生成，请勿手工修改。
//   这是**唯一一份**字段遍历代码：它只说「哪个字段、什么名字、什么 id」，
//   不关心落到 TOML 还是 FlatBuffers。新增格式后端不需要重新生成任何东西。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include <hgl/serialize/Archive.h>
#include <hgl/scene/impostor/ImpostorAssetData.h>
#include <hgl/asset/generated/ImpostorAssetMeta.gen.h>

namespace hgl::serialize
{
    template<> struct StructSerializer<hgl::scene::impostor::ImpostorSourceDependency>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "kind", v.kind);
            ar.Field(2, "uri", v.uri);
            ar.Field(3, "guid", v.guid);
            ar.Field(4, "content_hash", v.content_hash);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorSourceDependency; }
    };

    template<> struct StructSerializer<hgl::scene::impostor::ImpostorSourceLayerRef>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "guid", v.guid);
            ar.Field(2, "content_hash", v.content_hash);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorSourceLayerRef; }
    };

    template<> struct StructSerializer<hgl::scene::impostor::ImpostorSourceChannel>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "channel", v.channel);
            ar.Field(2, "array_uri", v.array_uri);
            ar.Field(3, "array_guid", v.array_guid);
            ar.Field(4, "format", v.format);
            ar.Field(5, "width", v.width);
            ar.Field(6, "height", v.height);
            ar.Field(7, "mipmaps", v.mipmaps);
            ar.Field(8, "mip_policy", v.mip_policy);
            ar.Field(9, "layer_count", v.layer_count);
            ar.Field(10, "content_hash", v.content_hash);
            ar.Field(11, "layers", v.layers);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorSourceChannel; }
    };

    template<> struct StructSerializer<hgl::scene::impostor::ImpostorViewRecord>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "layer", v.layer);
            ar.Field(2, "azimuth_index", v.azimuth_index);
            ar.Field(3, "elevation_index", v.elevation_index);
            ar.Field(4, "pole", v.pole);
            ar.Field(5, "azimuth_rad", v.azimuth_rad);
            ar.Field(6, "elevation_rad", v.elevation_rad);
            ar.Field(7, "direction", v.direction);
            ar.Field(8, "right", v.right);
            ar.Field(9, "up", v.up);
            ar.Field(10, "center", v.center);
            ar.Field(11, "half_extent", v.half_extent);
            ar.Field(12, "depth_min", v.depth_min);
            ar.Field(13, "depth_max", v.depth_max);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorViewRecord; }
    };

    template<> struct StructSerializer<hgl::scene::impostor::ImpostorSourceData>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "schema", v.schema);
            ar.Field(2, "id", v.id);
            ar.Field(3, "name", v.name);
            ar.Field(4, "mode", v.mode);
            ar.Field(5, "depth", v.depth);
            ar.Field(6, "view_distribution", v.view_distribution);
            ar.Field(7, "azimuth_count", v.azimuth_count);
            ar.Field(8, "elevation_count", v.elevation_count);
            ar.Field(9, "base_elevation_deg", v.base_elevation_deg);
            ar.Field(10, "min_elevation_deg", v.min_elevation_deg);
            ar.Field(11, "max_elevation_deg", v.max_elevation_deg);
            ar.Field(12, "ring_count", v.ring_count);
            ar.Field(13, "width", v.width);
            ar.Field(14, "height", v.height);
            ar.Field(15, "alpha_cutoff", v.alpha_cutoff);
            ar.Field(16, "light_direction", v.light_direction);
            ar.Field(17, "light_color", v.light_color);
            ar.Field(18, "ambient_color", v.ambient_color);
            ar.Field(19, "bounds_min", v.bounds_min);
            ar.Field(20, "bounds_max", v.bounds_max);
            ar.Field(21, "content_hash", v.content_hash);
            ar.Field(22, "dependencies", v.dependencies);
            ar.Field(23, "views", v.views);
            ar.Field(24, "channels", v.channels);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorSourceData; }
    };

    template<> struct StructSerializer<hgl::scene::impostor::ImpostorBakedLayerRef>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "guid", v.guid);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorBakedLayerRef; }
    };

    template<> struct StructSerializer<hgl::scene::impostor::ImpostorBakedChannel>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "channel", v.channel);
            ar.Field(2, "array_guid", v.array_guid);
            ar.Field(3, "format", v.format);
            ar.Field(4, "width", v.width);
            ar.Field(5, "height", v.height);
            ar.Field(6, "mipmaps", v.mipmaps);
            ar.Field(7, "mip_policy", v.mip_policy);
            ar.Field(8, "semantic", v.semantic);
            ar.Field(9, "color_space", v.color_space);
            ar.Field(10, "encoding", v.encoding);
            ar.Field(11, "layer_count", v.layer_count);
            ar.Field(12, "layers", v.layers);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorBakedChannel; }
    };

    template<> struct StructSerializer<hgl::scene::impostor::ImpostorBakedData>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "schema", v.schema);
            ar.Field(2, "id", v.id);
            ar.Field(3, "name", v.name);
            ar.Field(4, "mode", v.mode);
            ar.Field(5, "depth", v.depth);
            ar.Field(6, "view_distribution", v.view_distribution);
            ar.Field(7, "azimuth_count", v.azimuth_count);
            ar.Field(8, "elevation_count", v.elevation_count);
            ar.Field(9, "base_elevation_deg", v.base_elevation_deg);
            ar.Field(10, "min_elevation_deg", v.min_elevation_deg);
            ar.Field(11, "max_elevation_deg", v.max_elevation_deg);
            ar.Field(12, "ring_count", v.ring_count);
            ar.Field(13, "width", v.width);
            ar.Field(14, "height", v.height);
            ar.Field(15, "alpha_cutoff", v.alpha_cutoff);
            ar.Field(16, "light_direction", v.light_direction);
            ar.Field(17, "light_color", v.light_color);
            ar.Field(18, "ambient_color", v.ambient_color);
            ar.Field(19, "bounds_min", v.bounds_min);
            ar.Field(20, "bounds_max", v.bounds_max);
            ar.Field(21, "views", v.views);
            ar.Field(22, "channels", v.channels);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_ImpostorBakedData; }
    };

}//namespace hgl::serialize
