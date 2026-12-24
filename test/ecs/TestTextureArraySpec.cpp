// TestTextureArraySpec.cpp —— 「示例把数组层清单搬进文件」这件事的门禁（无需图形设备）：
//
//   1. `res/image/texarray/` 下每个 `.texarray.toml` 都能解析，层数、ID/GUID 与真源一致；
//   2. 层名缺省值取自「父目录/文件名主干」—— 只取主干会让 10 层 baseColor 撞车；
//   3. 坏输入一律**整张拒绝**并给出定位（缺 schema / 空 layers / rt: 层 / 嵌套数组 /
//      层名重复 / 未知键 / 超层数），不返回半成品；
//   4. `texarray:` URI → 规约文件路径的映射（`@name` / `file:` / 非数组→空）；
//   5. 四个迁移过的示例源码里已经没有裸 `CreateTexture2DArray` 与文件夹名数组，
//      且其 `texarray:` 引用可以出现在**配套配方文件**里（示例只留"每格图层号 = 行号"
//      这类运行期差异）。
//
// 第 5 条是这次迁移的验收线：数组的手工装配流程（探针 → 建空数组 → 逐层填）必须
// 只出现在 `TextureManager::BuildTextureArray` 里。

#include <hgl/filesystem/FileSystem.h>
#include <hgl/scene/assets/AssetSourceMount.h>
#include <hgl/scene/assets/TextureArraySpec.h>
#include <hgl/scene/assets/TextureArrayAssetData.h>
#include <hgl/scene/vulkan/assets/TextureArrayLayout.h>
#include <hgl/scene/texture/TextureLoader.h>
#include <hgl/asset/generated/TextureArraySerialize.gen.h>
#include <hgl/asset/AssetURI.h>
#include <hgl/serialize/FlatCodec.h>
#include <hgl/scene/assets/TextureURI.h>
#include <hgl/mtl/MaterialTextureProjection.h>
#include <hgl/mtl/MaterialRecipeFile.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::vulkan;



using namespace hgl;

namespace render = hgl::render;

namespace
{
    int g_failed = 0;

    void Check(const bool condition, const char *what)
    {
        if (condition)
            return;

        GLogError(u8"TestTextureArraySpec 失败: %s", what);
        ++g_failed;
    }

    bool ReadText(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    /// 顶层 schema/name/mipmaps + 若干层，拼成一份合法规约文本。
    AnsiString MakeSpec(int layer_count, const char *name = "unit_test_array")
    {
        AnsiString text("schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"");
        text += name;
        text += "\"\n";

        for (int i = 0; i < layer_count; ++i)
        {
            text += "\n[[layers]]\nuri = \"file:res/image/folder";
            text += AnsiString::numberOf(static_cast<uint>(i));
            text += "/baseColor.Tex2D\"\n";
        }

        return text;
    }

    scene::TextureArraySpecParseResult Parse(const AnsiString &text,
                                             scene::TextureArraySpec &out,
                                             scene::TextureArraySpecParseError *err = nullptr)
    {
        return scene::ParseTextureArraySpecText(text.c_str(),
                                                static_cast<int>(text.Length()),
                                                out, err);
    }

    /// 1. 真实规约文件：层数与示例用法对齐。
    struct FileLedger
    {
        const char *path;
        const char *name;
        int         layers;
        uint32_t    width;
        uint32_t    height;
        const char *format;
        uint32_t    mipmaps;
        const char *mip_policy;
    };

    const FileLedger kLedger[] =
    {
        { "res/image/texarray/pbr_10x10_baseColor.texarray.toml", "pbr_10x10_baseColor", 10, 1024, 1024, "BC7UN", 9, "source" },
        { "res/image/texarray/pbr_10x10_normal.texarray.toml",    "pbr_10x10_normal",    10, 1024, 1024, "BC5UN", 9, "source" },
        { "res/image/texarray/alpha_checker_baseColor.texarray.toml", "alpha_checker_baseColor", 1, 256, 256, "RGBA8UN", 1, "source" },
        { "res/image/texarray/alpha_checker_white.texarray.toml",     "alpha_checker_white",     1, 256, 256, "RGBA8UN", 1, "source" },
        { "res/image/texarray/single_sphere_near_baseColor.texarray.toml", "single_sphere_near_baseColor", 1, 1024, 1024, "BC7UN", 9, "source" },
        { "res/image/texarray/single_sphere_near_normal.texarray.toml",    "single_sphere_near_normal",    1, 1024, 1024, "BC5UN", 9, "source" },
        { "res/image/texarray/freepik_icons.texarray.toml", "freepik_icons", 4, 512, 512, "BC7UN", 8, "source" },
        { "res/image/texarray/mip_levels_bc7.texarray.toml", "mip_levels_bc7", 1, 256, 256, "BC7UN", 7, "source" },
        { "res/image/texarray/mip_levels_rgba8.texarray.toml", "mip_levels_rgba8", 1, 256, 256, "RGBA8UN", 9, "source" },
    };

    bool TestRealFiles()
    {
        const int count = int(sizeof(kLedger) / sizeof(kLedger[0]));

        for (int i = 0; i < count; ++i)
        {
            const FileLedger &entry = kLedger[i];

            scene::TextureArraySpec spec;
            scene::TextureArraySpecParseError err;

            if (scene::ParseTextureArraySpecFile(ToOSString(entry.path), spec, &err)
                != scene::TextureArraySpecParseResult::OK)
            {
                GLogError(u8"TestTextureArraySpec: 规约解析失败 %s：%s",
                          entry.path, err.Format().c_str());
                return false;
            }

            Check(spec.name == entry.name, "规约名与文件名主干一致");
            Check(spec.layers.GetCount() == entry.layers, "层数与台账一致");
            Check(spec.width == entry.width && spec.height == entry.height, "尺寸与台账一致");
            Check(spec.format == entry.format, "格式与台账一致");
            Check(spec.mipmaps == entry.mipmaps && spec.mip_policy == entry.mip_policy, "mip 契约与台账一致");
            Check(spec.schema == scene::kTextureArraySpecSchema, "schema 与引擎版本一致");
            Check(!spec.id.IsEmpty(), "已同步数组保留权威 ID");

            // 每层都是磁盘纹理，且名字/身份非空
            for (int k = 0; k < spec.layers.GetCount(); ++k)
            {
                const scene::TextureArrayLayerSpec &layer = *spec.layers[k];

                Check(!layer.name.IsEmpty(), "每层都有名字");
                Check(!layer.uri.IsEmpty(), "每层都有来源 URI");
                Check(!layer.guid.IsEmpty() && !layer.content_hash.IsEmpty(),
                      "同步后的层 GUID 与内容哈希齐全");

                const scene::TextureURI uri = scene::TextureURI::Parse(layer.uri);
                Check(uri.IsValid() && !uri.IsRenderTarget() && !uri.IsTextureArray(),
                      "每层都是可上传的磁盘纹理");
            }
        }

        return true;
    }

    bool TestFiftyLayerArrayStaysIndependent()
    {
        scene::TextureArraySpec spec;
        scene::TextureArraySpecParseError err;
        if (scene::ParseTextureArraySpecFile(
                OS_TEXT("res/image/icon/freepik/freepik_icons_50.texarray/freepik_icons_50.texarray.toml"),
                spec, &err) != scene::TextureArraySpecParseResult::OK)
        {
            GLogError(u8"TestTextureArraySpec: 50 层数组解析失败：%s", err.Format().c_str());
            return false;
        }
        Check(spec.name == "freepik_icons_50", "50 层逻辑名保持");
        Check(spec.id == "01a28a3c5817730193e43da378dd6a91", "50 层数组 ID 保持不变");
        Check(spec.layers.GetCount() == 50, "50 层数量保持");
        Check(spec.format == "BC7UN" && spec.width == 512 && spec.height == 512
              && spec.mipmaps == 8 && spec.mip_policy == "source",
              "50 层尺寸/格式/mip 契约保持");
        const bool endpoints = spec.layers.GetCount() == 50
            && spec.layers[0]->name == "icon_001"
            && spec.layers[49]->name == "icon_050"
            && spec.layers[0]->guid == "01a1c351ff4c792f9e08bdc2ae0b059f"
            && spec.layers[49]->guid == "01a1c351ff577a6b9b64397140ceefa1";
        Check(endpoints, "50 层首尾顺序与 GUID 保持");
        bool unique = true;
        for (int i = 0; i < spec.layers.GetCount() && unique; ++i)
            for (int j = i + 1; j < spec.layers.GetCount(); ++j)
                if (spec.layers[i]->guid == spec.layers[j]->guid)
                    unique = false;
        Check(unique, "50 层 GUID 唯一");
        return true;
    }

    bool TestNamedArrayResolvesThroughResIndex()
    {
        AnsiString mount_error;
        if (!scene::MountDefaultAssetSources(&mount_error))
        {
            GLogError(u8"TestTextureArraySpec: 默认挂载失败: %s", mount_error.c_str());
            return false;
        }
        const scene::TextureURI named = scene::TextureURI::Parse(OS_TEXT("texarray:@pbr_10x10_baseColor"));
        const OSString resolved = scene::ResolveTextureArraySpecPath(named);
        Check(!resolved.IsEmpty() && hgl::filesystem::FileExist(resolved),
              "@name 经 res 索引解析到真实规约文件");
        Check(resolved.FindSubStringPosition(OS_TEXT("image")) >= 0
              && resolved.FindSubStringPosition(OS_TEXT("texarray")) >= 0,
              "@name 默认解析落在 res/image/texarray");
        const scene::TextureURI by_id = scene::TextureURI::Parse(
            OS_TEXT("texarray:pack(res):id:01a28d06a231764fb554207999b2bb4c"));
        const OSString id_path = scene::ResolveTextureArraySpecPath(by_id);
        Check(!id_path.IsEmpty() && hgl::filesystem::FileExist(id_path),
              "pack(res):id: 经索引解析到开发态数组规约");
        scene::UnmountAllAssetSources();
        return true;
    }

    bool TestMigratedRecipesResolveArrayChains()
    {
        const char *recipes[] = {
            "res/asset/recipe/Examples/Texture/TextureAsyncArray.UnlitTexture.recipe.toml",
            "res/asset/recipe/Examples/Texture/TextureMipLevels.ArrayBc7.recipe.toml",
            "res/asset/recipe/Examples/Texture/TextureMipLevels.ArrayRgba8.recipe.toml",
            "res/asset/recipe/Examples/Texture/TextureRectArray.UnlitTexture.recipe.toml",
            "res/asset/recipe/Examples/Material/06e.SingleSphereSwitch.Near.recipe.toml",
            "res/asset/recipe/Examples/Material/PBRSpheres.LitBillboard.recipe.toml",
            "res/asset/recipe/Examples/Shadow/AlphaTestShadow.Ground.recipe.toml",
            "res/asset/recipe/Examples/Shadow/AlphaTestShadow.Lit.recipe.toml",
            "res/asset/recipe/Examples/Shadow/AlphaTestShadow.LitMasked.recipe.toml",
            "res/asset/recipe/Examples/Shadow/CascadeShadowMap.Lit.recipe.toml",
            "res/asset/recipe/Examples/Shadow/CascadeShadowMap.AlphaTest.recipe.toml",
            "res/asset/recipe/PBRSpheres.recipe.toml"
        };
        AnsiString mount_error;
        if (!scene::MountDefaultAssetSources(&mount_error))
        {
            GLogError(u8"TestTextureArraySpec: 配方迁移挂载失败: %s", mount_error.c_str());
            return false;
        }

        int total_refs = 0;
        for (const char *recipe_path : recipes)
        {
            AnsiString text;
            Check(ReadText(ToOSString(recipe_path), text), "迁走的配方文件可读");
            Check(text.FindSubStringPosition("ShaderLibrary") < 0, "配方源码不再引用 ShaderLibrary");
            hgl::mtl::MaterialRecipeFileData data;
            hgl::mtl::MaterialRecipeSpec spec_in;
            const bool parsed = hgl::mtl::ParseMaterialRecipeFile(
                text.c_str(), text.Length(), data, &spec_in) == hgl::mtl::MaterialRecipeFileParseResult::OK;
            Check(parsed, "迁移配方可解析");
            int refs = 0;
            for (const auto &tex : spec_in.textures)
            {
                const auto &rid = tex->resource_id.value;
                if (!rid.StartsWith("texarray:"))
                    continue;
                ++refs;
                ++total_refs;
                const AnsiString rid_text(rid.c_str());
                const scene::TextureURI uri = scene::TextureURI::Parse(ToOSString(rid_text.c_str()));
                const OSString spec_path = scene::ResolveTextureArraySpecPath(uri);
                Check(!spec_path.IsEmpty() && hgl::filesystem::FileExist(spec_path),
                      "配方数组引用解析到真实 res 规约");
                scene::TextureArraySpec spec;
                scene::TextureArraySpecParseError err;
                const bool loaded = scene::LoadTextureArraySpec(uri, spec, &err);
                if (!loaded)
                    GLogError(u8"TestTextureArraySpec: 配方 %s 数组 %s 解析失败: %s",
                              recipe_path, rid_text.c_str(), err.Format().c_str());
                Check(loaded && !spec.id.IsEmpty() && spec.layers.GetCount() > 0,
                      "配方数组规约含权威 ID 与有序层");
                bool layers_ok = loaded && spec.layers.GetCount() > 0;
                for (int i = 0; layers_ok && i < spec.layers.GetCount(); ++i)
                {
                    const auto &layer = *spec.layers[i];
                    layers_ok = !layer.guid.IsEmpty() && !layer.uri.IsEmpty()
                        && (layer.uri.FindSubStringPosition(OS_TEXT("pack(res):id:")) >= 0
                            || layer.uri.FindSubStringPosition(OS_TEXT("pack(res):")) >= 0);
                }
                Check(layers_ok, "配方数组层身份/来源有序且属于 res");
            }
            Check(refs > 0, "每个迁移的数组配方至少解析一个数组引用");
        }
        Check(total_refs >= 15, "迁移配方数组引用链总数覆盖全部迁移项");
        scene::UnmountAllAssetSources();
        return true;
    }

    /// 2. 缺省层名带父目录，10 层同文件名也不撞车。
    bool TestDefaultLayerName()
    {
        AnsiString text("schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"naming\"\n");
        text += "\n[[layers]]\nuri = \"file:res/image/pbr/Concrete_Plain/baseColor.Tex2D\"\n";
        text += "\n[[layers]]\nuri = \"file:res/image/pbr/Fresco_Decor_Wallpaper/baseColor.Tex2D\"\n";

        scene::TextureArraySpec spec;
        if (Parse(text, spec) != scene::TextureArraySpecParseResult::OK)
            return false;

        Check(spec.layers.GetCount() == 2, "两层都被接受");

        // 只取主干会是两个 "baseColor"，那样第二层必报「层名重复」
        Check(spec.layers[0]->name == "Concrete_Plain/baseColor", "首层名 = 父目录/主干");
        Check(spec.layers[1]->name == "Fresco_Decor_Wallpaper/baseColor", "次层名 = 父目录/主干");

        // 显式写的 name 优先于推导值
        AnsiString explicit_text("schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"explicit\"\n");
        explicit_text += "\n[[layers]]\nname = \"first\"\nuri = \"file:res/image/a/baseColor.Tex2D\"\n";
        explicit_text += "\n[[layers]]\nuri = \"file:res/image/a/baseColor.Tex2D\"\n";

        scene::TextureArraySpec explicit_spec;
        Check(Parse(explicit_text, explicit_spec) == scene::TextureArraySpecParseResult::OK,
              "显式名与推导名不同即允许（同文件不同层也算一层）");
        Check(explicit_spec.layers[0]->name == "first", "显式 name 覆盖推导值");

        return true;
    }

    /// 3. 坏输入整张拒绝。
    bool TestRejectsBadInput()
    {
        struct Case
        {
            const char *text;
            scene::TextureArraySpecParseResult expect;
            const char *what;
        };

        const Case cases[] =
        {
            { "", scene::TextureArraySpecParseResult::Skipped, "空输入只算 Skipped" },

            { "name = \"a\"\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "缺 schema 被拒" },

            { "schema = 2\nname = \"a\"\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "schema 版本不符被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "缺 name 被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"\"\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "空 name 被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "缺 layers 被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\nlayers = []\n",
              scene::TextureArraySpecParseResult::InvalidValue, "空 layers 被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\nmipmaps = 33\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "mipmaps 越界被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\n[[layers]]\nuri = \"rt:GBuffer:depth\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "rt: 层被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\n[[layers]]\nuri = \"texarray:@other\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "嵌套数组被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n"
              "\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::InvalidValue, "层名重复被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\nunknown = 1\n[[layers]]\nuri = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::UnknownKey, "未知根键被拒" },

            { "schema = 2\nwidth = 16\nheight = 16\nformat = \"RGBA8UN\"\nmipmaps = 1\nmip_policy = \"source\"\nname = \"a\"\n[[layers]]\nsource = \"file:x/baseColor.Tex2D\"\n",
              scene::TextureArraySpecParseResult::UnknownKey, "未知层键被拒" },
        };

        const int count = int(sizeof(cases) / sizeof(cases[0]));

        for (int i = 0; i < count; ++i)
        {
            scene::TextureArraySpec spec;
            scene::TextureArraySpecParseError err;

            const AnsiString text(cases[i].text);
            const scene::TextureArraySpecParseResult got = Parse(text, spec, &err);

            if (got != cases[i].expect)
            {
                GLogError(u8"TestTextureArraySpec: %s（得到 %s）",
                          cases[i].what,
                          scene::GetTextureArraySpecParseResultName(got));
                return false;
            }

            if (got != scene::TextureArraySpecParseResult::Skipped
             && got != scene::TextureArraySpecParseResult::OK)
                Check(!err.detail.IsEmpty(), "拒绝时给出原因");
        }

        // 超层数：64 层是上限，65 层必须拒
        scene::TextureArraySpec ok_spec;
        Check(Parse(MakeSpec(scene::kTextureArrayMaxLayers), ok_spec)
                  == scene::TextureArraySpecParseResult::OK,
              "64 层（上限）被接受");

        scene::TextureArraySpec too_many;
        Check(Parse(MakeSpec(scene::kTextureArrayMaxLayers + 1), too_many)
                  == scene::TextureArraySpecParseResult::InvalidValue,
              "65 层被拒");

        return true;
    }

    /// 4. URI → 规约路径映射。
    bool TestUriResolution()
    {
        const scene::TextureURI named  = scene::TextureURI::Parse(OS_TEXT("texarray:@pbr_10x10_baseColor"));
        const scene::TextureURI filed  = scene::TextureURI::Parse(OS_TEXT("texarray:file:res/image/texarray/x.texarray.toml"));
        const scene::TextureURI plain  = scene::TextureURI::Parse(OS_TEXT("res/image/a/baseColor.Tex2D"));
        const scene::TextureURI rt     = scene::TextureURI::Parse(OS_TEXT("rt:GBuffer:depth"));

        Check(named.IsTextureArray(), "texarray: 认成数组方案");
        Check(filed.IsTextureArray(), "texarray:file: 认成数组方案");
        Check(!plain.IsTextureArray(), "裸路径不是数组");
        Check(!rt.IsTextureArray(), "rt: 不是数组");

        const scene::TextureURI octa = scene::TextureURI::Parse(OS_TEXT("file:res/image/sky.TexOct"));
        const scene::TextureURI octa_upper = scene::TextureURI::Parse(OS_TEXT("C:\\image\\sky.TEXOCT"));
        const scene::TextureURI cube_octa = scene::TextureURI::Parse(OS_TEXT("cubefile:res/image/sky.TexOct"));
        const scene::TextureURI rt_octa = scene::TextureURI::Parse(OS_TEXT("rt:sky.TexOct"));
        const scene::TextureURI suffix = scene::TextureURI::Parse(OS_TEXT("res/image/sky.TexOct.backup"));
        Check(octa.IsOctahedralFile() && octa_upper.IsOctahedralFile(),
              ".TexOct 文件按扩展名识别 Octahedral，大小写不敏感");
        Check(!plain.IsOctahedralFile() && !cube_octa.IsOctahedralFile()
              && !rt_octa.IsOctahedralFile() && !suffix.IsOctahedralFile(),
              "普通纹理、立方纹理、RT 和非末尾扩展名不视为 Octahedral 文件");

        // pack(): 包裹寻址仍是 File 形态，path 保留原文，ToString() 不补 file:
        const scene::TextureURI pack = scene::TextureURI::Parse(OS_TEXT("pack(res):image/lena.Tex2D"));
        Check(pack.IsValid() && pack.IsFile() && pack.IsPackURI(), "pack() 认成 File 包裹寻址");
        Check(pack.GetPackName() == OS_TEXT("res")
              && pack.GetPackTarget() == OS_TEXT("image/lena.Tex2D"),
              "pack() 名字与目标切分正确");
        Check(pack.ToString() == OS_TEXT("pack(res):image/lena.Tex2D"),
              "pack() 原文回写，不退化成 file:pack()");

        const scene::TextureURI pack_octa = scene::TextureURI::Parse(OS_TEXT("pack(res):image/sky.TexOct"));
        Check(pack_octa.IsPackURI() && pack_octa.IsOctahedralFile(),
              "pack() 的 .TexOct 仍按扩展名识别");

        const scene::TextureURI file_pack = scene::TextureURI::Parse(OS_TEXT("file:pack(res):image/a.Tex2D"));
        Check(file_pack.IsPackURI() && file_pack.GetPackName() == OS_TEXT("res"),
              "file:pack() 归一成包裹寻址");

        // ── 类型前缀写法：tex2d/texcube/texoct（目标可不带容器扩展名，可叠加 pack()）──
        const scene::TextureURI t2d    = scene::TextureURI::Parse(OS_TEXT("tex2d:res/image/lena.Tex2D"));
        const scene::TextureURI t2d_p  = scene::TextureURI::Parse(OS_TEXT("tex2d:pack(res):image/lena"));
        const scene::TextureURI tcube  = scene::TextureURI::Parse(OS_TEXT("texcube:pack(res):image/sky_irradiance"));
        const scene::TextureURI toct   = scene::TextureURI::Parse(OS_TEXT("texoct:res/image/sky"));
        const scene::TextureURI toct_p = scene::TextureURI::Parse(OS_TEXT("texoct:pack(res):image/sky_prefilter"));
        Check(t2d.IsFile() && t2d.path == OS_TEXT("res/image/lena.Tex2D"),
              "tex2d: 解析为 File 形态");
        Check(t2d_p.IsFile() && t2d_p.IsPackURI() && t2d_p.GetPackTarget() == OS_TEXT("image/lena"),
              "tex2d: 的目标可以是 pack() 形态");
        Check(tcube.IsCubeFile() && tcube.IsPackURI() && tcube.GetPackName() == OS_TEXT("res"),
              "texcube: 解析为 CubeFile 且支持 pack()");
        Check(toct.IsOctaFile() && toct.IsOctahedralFile() && toct.IsDiskFile(),
              "texoct: 解析为 OctaFile，前缀即判八面体");
        Check(toct_p.IsPackURI() && toct_p.IsOctahedralFile(),
              "texoct:pack() 同时认包裹与八面体");
        Check(toct.ToString() == OS_TEXT("texoct:res/image/sky"),
              "texoct: 的 ToString() 原文回写");
        Check(tcube.ToString() == OS_TEXT("cubefile:pack(res):image/sky_irradiance"),
              "texcube: 与 cubefile: 同形态回写");
        Check(!tcube.IsOctahedralFile() && !t2d_p.IsOctahedralFile(),
              "texcube/tex2d 前缀不受八面体判定影响");

        // 坏形态一律判非法：缺定界符、空名字、空目标、名字里带冒号
        Check(!scene::TextureURI::Parse(OS_TEXT("pack(res)image/a.Tex2D")).IsValid()
              && !scene::TextureURI::Parse(OS_TEXT("pack():image/a.Tex2D")).IsValid()
              && !scene::TextureURI::Parse(OS_TEXT("pack(res):")).IsValid()
              && !scene::TextureURI::Parse(OS_TEXT("pack(a:b):image/a.Tex2D")).IsValid()
              && !scene::TextureURI::Parse(OS_TEXT("pack(a b):image/a.Tex2D")).IsValid(),
              "坏 pack() 形态判非法，不当磁盘路径放行（名字语法与 AssetURI 同源）");

        Check(named.IsValid() && named.IsArrayByName()
              && named.GetArrayName() == OS_TEXT("pbr_10x10_baseColor"),
              "@name 的 GetArrayName() 只留名字");
        Check(named.path == OS_TEXT("@pbr_10x10_baseColor"),
              "@name 的 path 保留 @ 前缀");

        const OSString resolved = scene::ResolveTextureArraySpecPath(named);
        Check(resolved == OSString(scene::kTextureArrayDefaultDirectory)
                        + OSString(OS_TEXT("pbr_10x10_baseColor"))
                        + OSString(scene::kTextureArraySpecExtension),
              "@name → 默认目录 + 名字 + .texarray.toml");

        Check(scene::ResolveTextureArraySpecPath(filed)
                  == OS_TEXT("res/image/texarray/x.texarray.toml"),
              "file: 原样返回路径");

        Check(scene::ResolveTextureArraySpecPath(plain).IsEmpty(), "非数组 URI 得到空路径");
        Check(scene::ResolveTextureArraySpecPath(rt).IsEmpty(), "rt: URI 得到空路径");

        Check(scene::MakeTextureArrayNameFromPath(
                  OS_TEXT("res/image/texarray/pbr_10x10_baseColor.texarray.toml"))
              == "pbr_10x10_baseColor",
              "文件名主干（去掉 .texarray.toml）推导数组名");

        // URI 文本往返
        Check(named.ToString() == OS_TEXT("texarray:@pbr_10x10_baseColor"),
              "ToString 输出 texarray:@name");

        return true;
    }

    /// `ProbeTextureURI`：无扩展名 URI 的磁盘探测（用仓库真实夹具，CWD=仓库根）。
    bool TestProbeTextureURI()
    {
        const OSString stem   = OS_TEXT("res/image/Environments/sky_34_2k/sky_34_cubemap_2k/sky_34_cubemap_2k");
        const OSString irrad  = OS_TEXT("res/image/Environments/sky_34_2k/sky_34_cubemap_2k/sky_34_cubemap_2k_irradiance");

        // 裸路径：默认按 2D 候选（.Tex2D 优先），同名词干的 .TexCube/.TexOct 不许抢
        Check(scene::ProbeTextureURI(OS_TEXT("res/image/lena")) == OS_TEXT("res/image/lena.Tex2D"),
              "裸无扩展名路径探测出 .Tex2D 别名");
        Check(scene::ProbeTextureURI(stem) == stem + OS_TEXT(".Tex2D"),
              "同名多形态词干按 File 假设命中 .Tex2D");

        // 调用方声明形态：cube / octa 各自命中自己的别名，互不串
        Check(scene::ProbeTextureURI(stem, scene::TextureURIKind::CubeFile) == stem + OS_TEXT(".TexCube"),
              "CubeFile 假设命中 .TexCube（与 .Tex2D 同词干不混淆）");
        Check(scene::ProbeTextureURI(stem, scene::TextureURIKind::OctaFile) == stem + OS_TEXT(".TexOct"),
              "OctaFile 假设命中 .TexOct");
        Check(scene::ProbeTextureURI(irrad, scene::TextureURIKind::CubeFile) == irrad + OS_TEXT(".TexCube"),
              "只有 .TexCube/.TexOct 的 irradiance 按 cube 探测成功");
        Check(scene::ProbeTextureURI(irrad) == irrad,
              "irradiance 按 2D 候选全部落空 ⇒ 原样返回，绝不乱补扩展名");

        // scheme 形态：前缀保留 + 补全；cubefile:/texcube: 同候选
        Check(scene::ProbeTextureURI(OS_TEXT("tex2d:res/image/lena")) == OS_TEXT("tex2d:res/image/lena.Tex2D"),
              "tex2d: 前缀在探测结果里保留");
        Check(scene::ProbeTextureURI(OS_TEXT("texcube:") + irrad) == OS_TEXT("texcube:") + irrad + OS_TEXT(".TexCube"),
              "texcube: 前缀决定候选，忽略 assume");
        Check(scene::ProbeTextureURI(OS_TEXT("texoct:") + stem) == OS_TEXT("texoct:") + stem + OS_TEXT(".TexOct"),
              "texoct: 前缀探测 .TexOct");
        Check(scene::ProbeTextureURI(OS_TEXT("cubefile:") + irrad) == OS_TEXT("cubefile:") + irrad + OS_TEXT(".TexCube"),
              "cubefile: 旧写法同样探测");

        // 已带扩展名 / 非磁盘形态 / 不存在 ⇒ 原样返回
        Check(scene::ProbeTextureURI(OS_TEXT("res/image/lena.Tex2D")) == OS_TEXT("res/image/lena.Tex2D"),
              "已带扩展名不重复探测");
        // 扩展名判定取**最后一个**点：前面还能有点，只要末段落在容器表里就算已带扩展名
        Check(scene::ProbeTextureURI(OS_TEXT("res/image/mipmaps/MipLevels.RGBA8.Tex2D"))
                  == OS_TEXT("res/image/mipmaps/MipLevels.RGBA8.Tex2D"),
              "多点的完整名按最后一个点判定为已带扩展名");

        // 名字里的点不是扩展名：这种词干照样得按 kind 补全（历史漏网的一支）。
        Check(scene::ProbeTextureURI(OS_TEXT("res/image/mipmaps/MipLevels.RGBA8"))
                  == OS_TEXT("res/image/mipmaps/MipLevels.RGBA8.Tex2D"),
              "词干含点必须补出 .Tex2D（MipLevels.RGBA8）");
        Check(scene::ProbeTextureURI(OS_TEXT("res/image/mipmaps/MipLevels.BC7"))
                  == OS_TEXT("res/image/mipmaps/MipLevels.BC7.Tex2D"),
              "词干含点必须补出 .Tex2D（MipLevels.BC7）");
        // 原文本身就能命名时不改写：`.toml` 不在容器后缀表里，但文件真实存在。
        Check(scene::ProbeTextureURI(OS_TEXT("res/asset/recipe/TextureQuad.recipe.toml"))
                  == OS_TEXT("res/asset/recipe/TextureQuad.recipe.toml"),
              "原文命中的含点路径不许被补成 .Tex2D");
        Check(scene::ProbeTextureURI(OS_TEXT("rt:GBuffer:depth")) == OS_TEXT("rt:GBuffer:depth"),
              "rt: 非磁盘形态不探测");
        Check(scene::ProbeTextureURI(OS_TEXT("texarray:@pbr_10x10_baseColor"))
                  == OS_TEXT("texarray:@pbr_10x10_baseColor"),
              "texarray: 不探测");
        Check(scene::ProbeTextureURI(OS_TEXT("res/image/__no_such_texture_xyz"))
                  == OS_TEXT("res/image/__no_such_texture_xyz"),
              "全候选落空的原样返回");

        return true;
    }

    /// 去掉行注释后再做「不得出现 X」的断言 —— 注释里可以留历史说明，代码里不行。
    AnsiString StripLineComments(const AnsiString &src)
    {
        AnsiString out;
        const char *p = src.c_str();

        while (*p)
        {
            if (p[0] == '/' && p[1] == '/')
            {
                while (*p && *p != '\n')
                    ++p;

                continue;
            }

            out.Strcat(p, 1);
            ++p;
        }

        return out;
    }

    /// 5. 迁移过的示例不再手工装配数组。
    bool TestExampleSources()
    {
        struct ExampleEntry
        {
            const char *cpp_file;
            const char *recipe_files[3];
        };

        const ExampleEntry targets[] =
        {
            {
                "example/Shadow/CascadeShadowMap.cpp",
                {
                    "res/asset/recipe/Examples/Shadow/CascadeShadowMap.Lit.recipe.toml",
                    "res/asset/recipe/Examples/Shadow/CascadeShadowMap.AlphaTest.recipe.toml",
                    nullptr
                }
            },
            {
                // 2026-12 修正：`example/Material/PBRSpheres.cpp` 已不存在，使用同一份
                // `PBRSpheres` 配方与 `pbr_10x10_grid` 数据文件的示例现为
                // `PBRMeshTextureArrayGrid`。判据意图不变：该示例不得自己拼数组层。
                "example/Material/PBRMeshTextureArrayGrid.cpp",
                {
                    "res/asset/recipe/PBRSpheres.recipe.toml",
                    "res/asset/recipe/Examples/Material/PBRSpheres.LitBillboard.recipe.toml",
                    nullptr
                }
            },
            {
                "example/Material/SingleSphereMaterialSwitch.cpp",
                {
                    "res/asset/recipe/Examples/Material/06e.SingleSphereSwitch.Near.recipe.toml",
                    nullptr,
                    nullptr
                }
            },
            {
                "example/Shadow/AlphaTestShadow.cpp",
                {
                    "res/asset/recipe/Examples/Shadow/AlphaTestShadow.Lit.recipe.toml",
                    "res/asset/recipe/Examples/Shadow/AlphaTestShadow.Ground.recipe.toml",
                    nullptr
                }
            },
            {
                "example/Particles/GPUInstanceStaticParticles.cpp",
                {
                    nullptr,
                    nullptr,
                    nullptr
                }
            },
        };

        const int count = int(sizeof(targets) / sizeof(targets[0]));

        for (int i = 0; i < count; ++i)
        {
            AnsiString src;
            if (!ReadText(ToOSString(targets[i].cpp_file), src))
            {
                GLogError(u8"TestTextureArraySpec: 读不到示例源码（需在仓库根目录运行）: %s",
                          targets[i].cpp_file);
                return false;
            }

            const AnsiString code = StripLineComments(src);
            const char *text = code.c_str();

            if (strstr(text, "CreateTexture2DArray") != nullptr)
            {
                GLogError(u8"TestTextureArraySpec: %s 里还有裸 CreateTexture2DArray",
                          targets[i].cpp_file);
                return false;
            }

            if (strstr(text, "LoadTexture2DArray") != nullptr)
            {
                GLogError(u8"TestTextureArraySpec: %s 里还有逐层 LoadTexture2DArray",
                          targets[i].cpp_file);
                return false;
            }

            if (strstr(text, "PBR_FOLDER") != nullptr)
            {
                GLogError(u8"TestTextureArraySpec: %s 里还有文件夹名数组 PBR_FOLDER",
                          targets[i].cpp_file);
                return false;
            }

            if (strcmp(targets[i].cpp_file, "example/Particles/GPUInstanceStaticParticles.cpp") == 0
             && (strstr(text, "LoadStringList") != nullptr || strstr(text, "list.txt") != nullptr))
            {
                GLogError(u8"TestTextureArraySpec: 静态粒子示例不得自行读列表拼数组");
                return false;
            }

            // 数组句柄必须来自 texarray 规约（代码中直接引用，或在其关联的配方文件 [[textures]] 中引用）
            bool has_texarray = (strstr(text, "texarray:@") != nullptr)
                || (strstr(text, "texarray:pack(") != nullptr)
                || (strstr(text, "texarray:file:") != nullptr);
            if (!has_texarray)
            {
                for (int r = 0; r < 3 && targets[i].recipe_files[r] != nullptr; ++r)
                {
                    AnsiString recipe_text;
                    if (ReadText(ToOSString(targets[i].recipe_files[r]), recipe_text))
                    {
                        if (strstr(recipe_text.c_str(), "texarray:@") != nullptr)
                        {
                            has_texarray = true;
                            break;
                        }
                    }
                }
            }

            if (!has_texarray)
            {
                GLogError(u8"TestTextureArraySpec: %s 与其关联配方均未引用任何 texarray 规约",
                          targets[i].cpp_file);
                return false;
            }
        }

        return true;
    }

    // 投影推导：URI 类型前缀是第一真源，`.TexOct/.TexCube` 后缀仅作旧写法兜底。
    bool TestProjectionPrefix()
    {
        using ::hgl::mtl::MaterialTextureProjection;
        using ::hgl::mtl::ResolveMaterialTextureProjection;

        Check(ResolveMaterialTextureProjection("texcube:pack(res):image/sky34")
                  == MaterialTextureProjection::CubeMap,
              "texcube: 前缀推导为 CubeMap");
        Check(ResolveMaterialTextureProjection("cubefile:image/sky.TexCube")
                  == MaterialTextureProjection::CubeMap,
              "cubefile: 旧 scheme 同样推导为 CubeMap");
        Check(ResolveMaterialTextureProjection("TEXOCT:image/Environments/sky_34")
                  == MaterialTextureProjection::Octahedral,
              "texoct: 前缀大小写不敏感");
        Check(ResolveMaterialTextureProjection("tex2d:weird/suffix.TexCube")
                  == MaterialTextureProjection::Texture2D,
              "tex2d: 显式声明短路后缀兜底");
        Check(ResolveMaterialTextureProjection("pack(res):image/Brickwall/Albedo.Tex2D")
                  == MaterialTextureProjection::Texture2D,
              "pack 包裹普通贴图维持 2D");
        Check(ResolveMaterialTextureProjection("image/sky.TexOct")
                  == MaterialTextureProjection::Octahedral,
              "旧 .TexOct 后缀兜底仍生效");
        Check(ResolveMaterialTextureProjection("image/sky.TexCube")
                  == MaterialTextureProjection::CubeMap,
              "旧 .TexCube 后缀兜底仍生效");
        Check(ResolveMaterialTextureProjection(nullptr)
                  == MaterialTextureProjection::Texture2D,
              "空资源 id 回落 2D");

        return true;
    }

    bool TestSchema2Contract()
    {
        const AnsiString valid =
            "schema = 2\n"
            "id = \"0190f2c1000070008000000000000001\"\n"
            "name = \"icons\"\n"
            "width = 512\nheight = 512\nformat = \"BC7UN\"\n"
            "mipmaps = 7\nmip_policy = \"source\"\n"
            "[[layers]]\nname = \"first\"\nuri = \"pack(res):icon/a.Tex2D\"\n"
            "guid = \"0190f2c1000070008000000000000002\"\ncontent_hash = \"abc123\"\n"
            "[[layers]]\nname = \"second\"\nuri = \"pack(res):icon/b.Tex2D\"\n";

        scene::TextureArraySpec spec;
        scene::TextureArraySpecParseError err;
        Check(Parse(valid, spec, &err) == scene::TextureArraySpecParseResult::OK,
              "模式 2 显式契约解析成功");
        Check(spec.schema == 2 && spec.width == 512 && spec.height == 512,
              "模式 2 保留尺寸");
        Check(spec.format == "BC7UN" && spec.mipmaps == 7 && spec.mip_policy == "source",
              "模式 2 保留格式、mip 级数与策略");
        Check(spec.id == "0190f2c1000070008000000000000001", "模式 2 保留数组身份");
        Check(spec.layers.GetCount() == 2 && spec.layers[0]->name == "first"
              && spec.layers[1]->uri == OS_TEXT("pack(res):icon/b.Tex2D"),
              "模式 2 保留有序层");
        Check(spec.layers[0]->guid == "0190f2c1000070008000000000000002"
              && spec.layers[0]->content_hash == "abc123",
              "模式 2 保留工具字段");
        Check(spec.layers[1]->guid.IsEmpty(), "首次同步前允许空工具字段");
        Check(hgl::asset::ParseAssetType("texarray") == hgl::asset::AssetType::TextureArray
              && hgl::stricmp(hgl::asset::GetAssetTypeName(hgl::asset::AssetType::TextureArray), "texarray") == 0,
              "数组是独立资产类型且拼写唯一");
        Check(hgl::asset::ParseAssetType("tex") == hgl::asset::AssetType::Texture,
              "单张纹理类型保持不变");

        AnsiString missing_width = valid;
        missing_width.Replace("width = 512\n", "");
        Check(Parse(missing_width, spec) == scene::TextureArraySpecParseResult::InvalidValue,
              "模式 2 缺宽度被拒");

        AnsiString zero_mips = valid;
        zero_mips.Replace("mipmaps = 7", "mipmaps = 0");
        Check(Parse(zero_mips, spec) == scene::TextureArraySpecParseResult::InvalidValue,
              "模式 2 不允许由探针推断 mip");

        AnsiString too_many_mips = valid;
        too_many_mips.Replace("mipmaps = 7", "mipmaps = 11");
        Check(Parse(too_many_mips, spec) == scene::TextureArraySpecParseResult::InvalidValue,
              "模式 2 拒绝超过尺寸上限的 mip");

        AnsiString bad_policy = valid;
        bad_policy.Replace("mip_policy = \"source\"", "mip_policy = \"auto\"");
        Check(Parse(bad_policy, spec) == scene::TextureArraySpecParseResult::InvalidValue,
              "模式 2 拒绝未知 mip 策略");

        AnsiString bad_guid = valid;
        bad_guid.Replace("0190f2c1000070008000000000000002", "not-an-id");
        Check(Parse(bad_guid, spec) == scene::TextureArraySpecParseResult::InvalidValue,
              "模式 2 拒绝非法 GUID");

        scene::TextureArraySourceData src;
        src.id = "0190f2c1000070008000000000000001";
        src.name = "icons";
        src.width = 512;
        src.height = 512;
        src.format = "BC7UN";
        src.mipmaps = 7;
        src.mip_policy = "source";
        scene::TextureArraySourceLayer a;
        a.name = "b";
        a.uri = "pack(res):icon/b.Tex2D";
        a.guid = "0190f2c1000070008000000000000002";
        a.content_hash = "def";
        scene::TextureArraySourceLayer b;
        b.name = "a";
        b.uri = "pack(res):icon/a.Tex2D";
        b.guid = "0190f2c1000070008000000000000003";
        b.content_hash = "abc";
        src.layers.Add(new scene::TextureArraySourceLayer(a));
        src.layers.Add(new scene::TextureArraySourceLayer(b));

        hgl::ValueArray<uint8_t> bytes;
        Check(hgl::serialize::fb::EncodeToFlatBuffers(bytes, src), "作者态 FlatBuffers 编码");
        scene::TextureArraySourceData src_decoded;
        Check(hgl::serialize::fb::VerifyAndDecodeFlatBuffers(bytes.GetData(), bytes.GetCount(), src_decoded),
              "作者态 FlatBuffers 解码");
        Check(src_decoded.layers.GetCount() == 2 && src_decoded.layers[0]->name == "b"
              && src_decoded.layers[1]->guid == "0190f2c1000070008000000000000003",
              "作者态往返保持层顺序与工具字段");

        scene::TextureArrayBakedData baked;
        baked.id = src.id;
        baked.name = src.name;
        baked.width = src.width;
        baked.height = src.height;
        baked.format = src.format;
        baked.mipmaps = src.mipmaps;
        baked.mip_policy = src.mip_policy;
        scene::TextureArrayBakedLayer bl;
        bl.name = a.name;
        bl.guid = a.guid;
        baked.layers.Add(new scene::TextureArrayBakedLayer(bl));
        bytes.Clear();
        Check(hgl::serialize::fb::EncodeToFlatBuffers(bytes, baked), "发布态 FlatBuffers 编码");
        scene::TextureArrayBakedData baked_decoded;
        Check(hgl::serialize::fb::VerifyAndDecodeFlatBuffers(bytes.GetData(), bytes.GetCount(), baked_decoded),
              "发布态 FlatBuffers 解码");
        Check(baked_decoded.layers.GetCount() == 1 && baked_decoded.layers[0]->guid == bl.guid
              && baked_decoded.layers[0]->name == "b" && baked_decoded.id == baked.id,
              "发布态往返保持身份与顺序");

        return true;
    }

    bool TestArrayLayoutPolicy()
    {
        scene::TexPixelFormat rg8{};
        Check(scene::ParseTexturePixelFormatName("RGBA8UN", rg8) && rg8.channels == 4,
              "规范格式名解析到既有像素格式表");
        Check(hgl::stricmp(scene::GetTexturePixelFormatName(rg8), "RGBA8UN") == 0,
              "像素格式写回同一规范名");
        scene::TexPixelFormat bc7{};
        Check(scene::ParseTexturePixelFormatName("BC7UN", bc7) && bc7.channels == 0,
              "BC7 规范名解析成功");
        Check(hgl::stricmp(scene::GetTexturePixelFormatName(bc7), "BC7UN") == 0,
              "BC7 写回同一规范名");
        Check(!scene::ParseTexturePixelFormatName("NOT_A_FORMAT", bc7), "未知格式被拒");

        const AnsiString bc7_text =
            "schema = 2\nname = \"bc7\"\nwidth = 512\nheight = 512\nformat = \"BC7UN\"\n"
            "mipmaps = 1\nmip_policy = \"source\"\n[[layers]]\nuri = \"pack(res):a.Tex2D\"\n";
        scene::TextureArraySpec spec;
        Check(Parse(bc7_text, spec) == scene::TextureArraySpecParseResult::OK, "BC7 布局规格可解析");
        scene::TextureArrayLayout layout;
        AnsiString err;
        Check(scene::MakeTextureArrayLayout(spec, layout, &err), "BC7 布局建立");
        Check(layout.format == PF_BC7UN && layout.mipmaps == 1, "布局保留格式与 mip");

        scene::TextureArrayLayerPlan plan;
        scene::TextureArrayLayerError layer_error;
        Check(scene::PlanTextureArrayLayer(layout, 512, 512, layout.format, 7, false,
                                           &plan, &layer_error), "长源链可截断到目标级数");
        Check(plan.mode == scene::TextureArrayLayerMode::CopySourceMips && plan.copy_mips == 1
              && plan.logical_bytes == 262144, "单层 BC7 512 逻辑字节正确");
        Check(!scene::PlanTextureArrayLayer(layout, 256, 512, layout.format, 1, false,
                                            &plan, &layer_error)
              && layer_error == scene::TextureArrayLayerError::SizeMismatch, "尺寸不符被拒");
        Check(!scene::PlanTextureArrayLayer(layout, 512, 512, PF_RGBA8UN, 1, false,
                                            &plan, &layer_error)
              && layer_error == scene::TextureArrayLayerError::FormatMismatch, "格式不符被拒");

        spec.mipmaps = 7;
        spec.mip_policy = "generate";
        Check(scene::MakeTextureArrayLayout(spec, layout, &err), "BC7 七级布局建立");
        const bool compressed_gen_rejected =
            !scene::PlanTextureArrayLayer(layout, 512, 512, layout.format, 1, true,
                                          &plan, &layer_error);
        if (!compressed_gen_rejected || layer_error != scene::TextureArrayLayerError::CompressedGenerationUnsupported)
            GLogError(u8"块压缩生成错误码: %s", scene::GetTextureArrayLayerErrorName(layer_error));
        Check(compressed_gen_rejected
              && layer_error == scene::TextureArrayLayerError::CompressedGenerationUnsupported,
              "块压缩单级源禁止生成");
        Check(!scene::PlanTextureArrayLayer(layout, 512, 512, layout.format, 3, true,
                                            &plan, &layer_error)
              && layer_error == scene::TextureArrayLayerError::SourceMipsInsufficient,
              "源链部分不足禁止混合策略");

        const AnsiString rgba_text =
            "schema = 2\nname = \"rgba\"\nwidth = 4\nheight = 4\nformat = \"RGBA8UN\"\n"
            "mipmaps = 3\nmip_policy = \"generate\"\n"
            "[[layers]]\nuri = \"pack(res):a.Tex2D\"\n"
            "[[layers]]\nuri = \"pack(res):b.Tex2D\"\n"
            "[[layers]]\nuri = \"pack(res):c.Tex2D\"\n";
        scene::TextureArraySpec rgba;
        Check(Parse(rgba_text, rgba) == scene::TextureArraySpecParseResult::OK, "可生成布局规格可解析");
        scene::TextureArrayLayout rgba_layout;
        Check(scene::MakeTextureArrayLayout(rgba, rgba_layout, &err), "可生成布局建立");
        Check(scene::PlanTextureArrayLayer(rgba_layout, 4, 4, rgba_layout.format, 1, true,
                                           &plan, &layer_error)
              && plan.mode == scene::TextureArrayLayerMode::CopyBaseThenGenerate
              && plan.copy_mips == 1 && plan.generate_mips == 2 && plan.logical_bytes == 84,
              "非压缩单级源可生成到目标级数");
        Check(!scene::PlanTextureArrayLayer(rgba_layout, 4, 4, rgba_layout.format, 1, false,
                                            &plan, &layer_error)
              && layer_error == scene::TextureArrayLayerError::DeviceCapabilityMissing,
              "设备不支持生成时失败");
        Check(!scene::PlanTextureArrayLayer(rgba_layout, 4, 4, rgba_layout.format, 2, true,
                                            &plan, &layer_error),
              "源链 2 级不足目标 3 级时失败");

        const uint64 source_sizes[3] = {100, 200, 300};
        const uint64 staging_sizes[3] = {100, 200, 300};
        scene::TextureArrayByteBudget budget;
        const bool budget_ok = scene::ComputeTextureArrayBudget(rgba_layout, source_sizes, staging_sizes, 3, 2, 64,
                                                                budget, &err);
        if (!budget_ok)
            GLogError(u8"预算错误: %s", err.c_str());
        Check(budget_ok, "字节预算计算成功");
        Check(budget.logical_bytes == 252 && budget.io_bytes == 600 && budget.upload_bytes == 600
              && budget.staging_peak_bytes == 576, "三种字节口径与并发 staging 峰值正确");
        Check(!scene::ComputeTextureArrayBudget(rgba_layout, source_sizes, staging_sizes, 3, 2, 64,
                                                budget, &err)
              || budget.logical_bytes != 0, "预算可重复计算");

        const uint64 huge = ~static_cast<uint64>(0);
        const uint64 overflow_sources[3] = {huge, huge, 1};
        Check(!scene::ComputeTextureArrayBudget(rgba_layout, overflow_sources, staging_sizes, 3, 1, 64,
                                                budget, &err), "IO 字节溢出被拒");

        rgba.mip_policy = "source";
        Check(scene::MakeTextureArrayLayout(rgba, rgba_layout, &err), "source 策略布局建立");
        Check(!scene::PlanTextureArrayLayer(rgba_layout, 4, 4, rgba_layout.format, 1, true,
                                            &plan, &layer_error),
              "source 策略不允许生成");

        return true;
    }

    bool ReadWholeBytes(const OSString &path, ValueArray<uint8> &out)
    {
        io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        const int64 size = fis->GetSize();
        out.Resize(static_cast<int>(size));
        return fis->Read(out.GetData(), size) == size;
    }

    bool TestArraySpecBytesAndCubeDecode()
    {
        const scene::TextureURI uri = scene::TextureURI::Parse(OS_TEXT("texarray:@unit_test_array"));
        const AnsiString text = MakeSpec(3);
        scene::TextureArraySpec parsed;
        Check(scene::ParseTextureArraySpecBytes(uri, text.c_str(), text.Length(), false, parsed),
              "异步读回字节：TOML 规约解析成功");
        Check(parsed.layers.GetCount() == 3 && parsed.name == "unit_test_array",
              "异步字节解析字段一致");
        Check(!scene::ParseTextureArraySpecBytes(uri, "schema = 1\n", 11, false, parsed),
              "异步字节解析拒绝非法规约");

        ValueArray<uint8> tex2d;
        Check(ReadWholeBytes(OS_TEXT("res/image/lena.Tex2D"), tex2d), "读取 2D 测试纹理文件");

        scene::TextureFileHeader header;
        VkFormat format = VK_FORMAT_UNDEFINED;
        uint32 zero_bytes = 0, total2d = 0;
        Check(scene::DecodeTexture2DFromFileBytes(tex2d.GetData(), tex2d.GetCount(),
                                                  header, format, zero_bytes, total2d),
              "2D 文件字节解码成功");

        const int cube_size = static_cast<int>(scene::TextureFileHeaderLength)
                            + static_cast<int>(total2d) * 6;
        ValueArray<uint8> cube;
        cube.Resize(cube_size);
        memcpy(cube.GetData(), tex2d.GetData(), scene::TextureFileHeaderLength);
        for (int i = 0; i < 6; ++i)
            memcpy(cube.GetData() + scene::TextureFileHeaderLength + i * static_cast<int>(total2d),
                   tex2d.GetData() + scene::TextureFileHeaderLength,
                   static_cast<size_t>(total2d));

        scene::TextureFileHeader cube_header;
        VkFormat cube_format = VK_FORMAT_UNDEFINED;
        uint32 cube_zero = 0, cube_total = 0;
        Check(scene::DecodeTextureCubeFromFileBytes(cube.GetData(), cube.GetCount(),
                                                    cube_header, cube_format, cube_zero, cube_total),
              "Cube 六面字节解码成功");
        Check(cube_total == total2d * 6u && cube_zero == zero_bytes,
              "Cube 总字节 = 单面链 * 6");
        Check(!scene::DecodeTextureCubeFromFileBytes(cube.GetData(), cube.GetCount() - 1,
                                                      cube_header, cube_format, cube_zero, cube_total),
              "Cube 缺一面时解码拒绝");

        return true;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureArraySpec"));

    Check(TestRealFiles(), "九个 res 规约文件按台账解析");
    Check(TestFiftyLayerArrayStaysIndependent(), "50 层数组保持独立");
    Check(TestDefaultLayerName(), "缺省层名带父目录");
    Check(TestRejectsBadInput(), "坏输入整张拒绝");
    Check(TestUriResolution(), "texarray: URI → 规约路径");
    Check(TestNamedArrayResolvesThroughResIndex(), "@name 经 res 索引解析");
    Check(TestMigratedRecipesResolveArrayChains(), "迁移配方→数组规约→有序层链");
    Check(TestProbeTextureURI(), "无扩展名 URI 磁盘探测");
    Check(TestProjectionPrefix(), "URI 前缀推导采样投影");
    Check(TestExampleSources(), "示例不再手工装配数组");
    Check(TestSchema2Contract(), "模式 2 契约与生成编解码");
    Check(TestArrayLayoutPolicy(), "统一格式、mip 策略与字节预算");
    Check(TestArraySpecBytesAndCubeDecode(), "异步规约字节与 Cube 六面解码");

    if (g_failed > 0)
    {
        GLogError(u8"TestTextureArraySpec: %d 项失败", g_failed);
        return 1;
    }

    GLogInfo(u8"TestTextureArraySpec: 全部通过");
    return 0;
}




