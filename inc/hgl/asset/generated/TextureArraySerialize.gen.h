// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/AssetGen/asset_gen.py 生成，请勿手工修改。
//   这是**唯一一份**字段遍历代码：它只说「哪个字段、什么名字、什么 id」，
//   不关心落到 TOML 还是 FlatBuffers。新增格式后端不需要重新生成任何东西。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#pragma once

#include <hgl/serialize/Archive.h>
#include <hgl/scene/assets/TextureArrayAssetData.h>
#include <hgl/asset/generated/TextureArrayMeta.gen.h>

namespace hgl::serialize
{
    template<> struct StructSerializer<hgl::scene::TextureArraySourceLayer>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "name", v.name);
            ar.Field(2, "uri", v.uri);
            ar.Field(3, "guid", v.guid);
            ar.Field(4, "content_hash", v.content_hash);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_TextureArraySourceLayer; }
    };

    template<> struct StructSerializer<hgl::scene::TextureArraySourceData>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "schema", v.schema);
            ar.Field(2, "id", v.id);
            ar.Field(3, "name", v.name);
            ar.Field(4, "width", v.width);
            ar.Field(5, "height", v.height);
            ar.Field(6, "format", v.format);
            ar.Field(7, "mipmaps", v.mipmaps);
            ar.Field(8, "mip_policy", v.mip_policy);
            ar.Field(9, "layers", v.layers);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_TextureArraySourceData; }
    };

    template<> struct StructSerializer<hgl::scene::TextureArrayBakedLayer>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "name", v.name);
            ar.Field(2, "guid", v.guid);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_TextureArrayBakedLayer; }
    };

    template<> struct StructSerializer<hgl::scene::TextureArrayBakedData>
    {
        static constexpr bool defined = true;

        template<typename Self>
        static void Do(Archive &ar, Self &v)
        {
            ar.Field(1, "schema", v.schema);
            ar.Field(2, "id", v.id);
            ar.Field(3, "name", v.name);
            ar.Field(4, "width", v.width);
            ar.Field(5, "height", v.height);
            ar.Field(6, "format", v.format);
            ar.Field(7, "mipmaps", v.mipmaps);
            ar.Field(8, "mip_policy", v.mip_policy);
            ar.Field(9, "layers", v.layers);
        }
        static const hgl::asset::ClassMetaInfo *Meta()
        { return &hgl::asset::generated::Class_TextureArrayBakedData; }
    };

}//namespace hgl::serialize
