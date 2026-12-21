#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/asset/AssetAnnotation.h>
#include <hgl/type/String.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::scene
{
    /// 作者态层：名称与来源由作者维护，GUID/哈希只能由同步工具写入。
    struct HGL_ASSET_STRUCT TextureArraySourceLayer
    {
        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString name;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString uri;

        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString guid;

        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString content_hash;
    };

    /// 作者态模式 2。尺寸/格式/mip 是数组契约，不能从首层推断。
    struct HGL_ASSET_STRUCT TextureArraySourceData
    {
        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 schema = 2;

        HGL_PROPERTY(ReadOnly, Category = "Generated")
        AnsiString id;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString name;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 width = 0;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 height = 0;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString format;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 mipmaps = 0;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString mip_policy;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        ManagedArray<TextureArraySourceLayer> layers;
    };

    /// 发布态层：只有稳定名称与身份。
    struct HGL_ASSET_STRUCT TextureArrayBakedLayer
    {
        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString name;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString guid;
    };

    /// 发布态模式 2。不得包含作者路径、文件名或内容哈希。
    struct HGL_ASSET_STRUCT TextureArrayBakedData
    {
        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 schema = 2;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString id;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString name;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 width = 0;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 height = 0;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString format;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        uint32 mipmaps = 0;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        AnsiString mip_policy;

        HGL_PROPERTY(EditAnywhere, Category = "TextureArray")
        ManagedArray<TextureArrayBakedLayer> layers;
    };
}

