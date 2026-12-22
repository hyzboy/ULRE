// TestMaterialTextureHandles.cpp —— M5：配方描述与 Scene 纹理运行绑定隔离
//
// 背景：材质纹理有两条来源 —— 配方级 `RecipeTextureBinding::resource_id`（材质原型固有，
// 纯描述）与实体级 `MaterialTextureAuthoringResource::texture`（同名覆盖，Scene/ECS 运行时）。
// 描述层不保存 TextureHandle / TextureAsset*，跨帧句柄由 Scene 的 TextureManager 持有并按
// 资源身份解析；指针只能在原点借用。表释放/换代后解析必须 fail-closed。
//
// 本测试固化的可执行验收：
//   MT-1 行为：配方只写资源身份；Scene 句柄表按身份解析回活句柄/资产；空名/空 ID 被拒绝；
//        同名覆盖原位更新；Release 后 ID 与句柄解析均失败，描述保持不变
//   MT-2 契约：RecipeTextureBinding 不含 TextureHandle/TextureAsset/裸指针；AddTexture 不借
//        外部资产参数；收集路径在两条来源上都必须现场解析/借用，不缓存指针
//
// 运行：`TestMaterialTextureHandles`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/type/String.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestMaterialTextureHandles 失败（阶段 %d）: %s", g_phase, what);

            g_fail_log += AnsiString("[phase ");
            g_fail_log += AnsiString::numberOf(g_phase);
            g_fail_log += "] ";
            g_fail_log += what;
            g_fail_log += "\n";
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);

        if (!fis || fis->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    bool SegmentContainsNot(const AnsiString &src, const char *begin_needle,
                            const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) == nullptr;
    }

    // ── MT-1 行为：配方只存资源身份，Scene 句柄表按身份解析并 fail-closed ──
    void TestHandlesSurviveAndFailClosed()
    {
        scene::TextureManager manager(nullptr);

        const TextureHandle handle =
            manager.CreateTextureAsset(OS_TEXT("material-tex-test.Tex2D"), true);
        Check(handle.IsValid(), "MT-1 前置：纹理句柄必须有效");

        scene::TextureAsset *asset = manager.ResolveTextureAsset(handle);
        Check(asset != nullptr, "MT-1 前置：句柄必须能解析到资产");
        if (!asset)
            return;

        const U8String resource_id_u8 = asset->GetResourceId();
        Check(!resource_id_u8.IsEmpty(), "MT-1 资产必须提供资源身份");
        const std::string resource_id(
            reinterpret_cast<const char *>(resource_id_u8.c_str()),
            static_cast<size_t>(resource_id_u8.Length()));

        ::hgl::mtl::MaterialRecipe recipe;
        recipe.recipe_name = "material-tex-test";

        Check(!recipe.AddTexture("", resource_id, true, 0, asset->GetAutoMipmaps()),
              "MT-1 空纹理名必须被拒绝");
        Check(!recipe.AddTexture("base_color", "", true, 0, asset->GetAutoMipmaps()),
              "MT-1 空资源 ID 必须被拒绝");
        Check(recipe.textures.empty(), "MT-1 被拒绝的声明不得进入配方");
        Check(manager.ResolveTextureAssetByResourceId("texfile:does-not-exist.Tex2D") == nullptr,
              "MT-1 未知资源身份必须解析失败");
        Check(!manager.FindTextureAssetHandleByResourceId("").IsValid(),
              "MT-1 空资源身份不得解析出句柄");

        Check(recipe.AddTexture("base_color", resource_id, true, 0, asset->GetAutoMipmaps()),
              "MT-1 纯描述纹理绑定必须能进配方");

        Check(1 == static_cast<int>(recipe.textures.size()), "MT-1 配方必须恰好一条绑定");
        Check(recipe.textures[0].resource_id == resource_id,
              "MT-1 配方只存资源身份");
        Check(recipe.textures[0].required && recipe.textures[0].auto_mipmaps,
              "MT-1 配方保留 required/auto_mipmaps 描述位");

        Check(manager.FindTextureAssetHandleByResourceId(recipe.textures[0].resource_id.c_str()) == handle,
              "MT-1 Scene 句柄表必须按资源身份解析回原句柄");
        Check(manager.ResolveTextureAssetByResourceId(recipe.textures[0].resource_id.c_str()) == asset,
              "MT-1 Scene 句柄表必须按资源身份解析回原资产");

        // 同名覆盖：仅原位更新描述字段，不追加第二条。
        Check(recipe.AddTexture("base_color", "texfile:overwritten.Tex2D", false, 2, false),
              "MT-1 同名纹理声明必须允许覆盖");
        Check(recipe.textures.size() == 1
              && recipe.textures[0].resource_id == "texfile:overwritten.Tex2D"
              && !recipe.textures[0].required
              && recipe.textures[0].array_layer == 2,
              "MT-1 同名覆盖必须原位更新且保持唯一槽位");
        Check(recipe.AddTexture("base_color", resource_id, true, 0, asset->GetAutoMipmaps()),
              "MT-1 恢复原资源身份");

        // 实体级旁表资源：同一句柄
        ecs::MaterialTextureAuthoringResource authoring;
        authoring.texture = handle;
        authoring.required = true;

        Check(authoring.Borrow(&manager) == asset, "MT-1 旁表借用解析到同一资产");
        Check(authoring.HasSource(&manager), "MT-1 旁表必须能表达「有来源」");

        // 表释放后：句柄确定性失效，ID 解析与借用返回 nullptr（不得悬垂）
        manager.Release();

        Check(manager.ResolveTextureAsset(handle) == nullptr,
              "MT-1 表释放后句柄必须解析失败");
        Check(!manager.FindTextureAssetHandleByResourceId(resource_id.c_str()).IsValid(),
              "MT-1 表释放后资源身份不得再解析出句柄");
        Check(manager.ResolveTextureAssetByResourceId(resource_id.c_str()) == nullptr,
              "MT-1 表释放后资源身份解析必须 fail-closed");
        Check(authoring.Borrow(&manager) == nullptr,
              "MT-1 表释放后旁表借用必须 fail-closed 而不是返回旧指针");
        Check(!authoring.HasSource(&manager), "MT-1 表释放后不得再声称有来源");
        Check(recipe.textures[0].resource_id == resource_id,
              "MT-1 表释放不得改写配方里已登记的资源身份");

        // 资源退役：跨帧持有的描述不变，但 Scene 句柄与身份索引立即 fail-closed。
        const TextureHandle retire_handle =
            manager.CreateTextureAsset(OS_TEXT("material-tex-retire.Tex2D"), false);
        scene::TextureAsset *retire_asset = manager.ResolveTextureAsset(retire_handle);
        Check(retire_handle.IsValid() && retire_asset != nullptr,
              "MT-1 退役前置：纹理必须登记成功");
        if (retire_asset)
        {
            const U8String retire_id_u8 = retire_asset->GetResourceId();
            const std::string retire_id(
                reinterpret_cast<const char *>(retire_id_u8.c_str()),
                static_cast<size_t>(retire_id_u8.Length()));
            Check(manager.ResolveTextureAssetByResourceId(retire_id.c_str()) == retire_asset,
                  "MT-1 退役前资源身份必须解析到资产");
            Check(manager.RetireTextureAssetOnQuiesce(retire_handle, true),
                  "MT-1 静默证明后必须允许退役纹理");
            Check(manager.ResolveTextureAsset(retire_handle) == nullptr,
                  "MT-1 退役后旧句柄必须解析失败");
            Check(manager.ResolveTextureAssetByResourceId(retire_id.c_str()) == nullptr,
                  "MT-1 退役后资源身份索引必须立即失效");
        }
    }

    // ── MT-2 契约：描述层不持句柄/裸指针，借用只在现场 ──────────────────────
    void TestNoStoredPointers(const AnsiString &recipe_hdr, const AnsiString &side_hdr,
                              const AnsiString &collect_cpp)
    {
        // 配方绑定：纯描述，不含场景句柄或裸指针（该结构体内没有函数，可严格断言）
        Check(SegmentContainsNot(recipe_hdr, "struct RecipeTextureBinding", "};",
                                 "Texture2D *"),
              "MT-2 配方绑定不得含 Texture2D 指针成员");
        Check(SegmentContainsNot(recipe_hdr, "struct RecipeTextureBinding", "};",
                                 "TextureAsset"),
              "MT-2 配方绑定不得含 TextureAsset 成员");
        Check(SegmentContainsNot(recipe_hdr, "struct RecipeTextureBinding", "};",
                                 "TextureHandle"),
              "MT-2 配方绑定不得存 TextureHandle");
        Check(SegmentContains(recipe_hdr, "struct RecipeTextureBinding", "};",
                              "std::string resource_id;"),
              "MT-2 配方绑定必须以资源身份作为运行绑定键");
        Check(strstr(recipe_hdr.c_str(), "scene/vulkan/assets/TextureAsset.h") == nullptr,
              "MT-2 配方描述头不得反向依赖 Scene 纹理资产头");

        // 旁表资源：句柄仍由实体级授权持有（指针只允许作为 const 访问器瞬时返回值）。
        Check(SegmentContains(side_hdr, "struct MaterialTextureAuthoringResource", "};",
                              "hgl::TextureHandle texture;"),
              "MT-2 旁表资源必须存 TextureHandle");
        Check(SegmentContainsNot(side_hdr, "struct MaterialTextureAuthoringResource", "};",
                                 "Texture2D *"),
              "MT-2 旁表资源不得含 Texture2D 指针成员");
        Check(SegmentContains(side_hdr, "struct MaterialTextureAuthoringResource", "};",
                              "const hgl::scene::TextureAsset *Borrow("),
              "MT-2 旁表只能经 const 访问器瞬时借用资产");
        // 注：该结构体内多个访问器把借用结果存进**局部变量**（`TextureAsset *asset = Borrow(...)`），
        // 无法用子串区分成员与局部；上面的「只经 const 访问器借用」已足以钉住约定。

        // AddTexture：纯描述写入，不含借用资产或句柄
        Check(SegmentContains(recipe_hdr, "inline bool MaterialRecipe::AddTexture(", "\n    }",
                              "resource_id.empty()"),
              "MT-2 AddTexture 必须校验资源身份");
        Check(SegmentContainsNot(recipe_hdr, "inline bool MaterialRecipe::AddTexture(", "\n    }",
                                 "borrowed_asset"),
              "MT-2 AddTexture 不得接受借用资产参数");

        // 收集路径：两条来源都必须现场借用/解析
        Check(SegmentContains(collect_cpp, "const scene::TextureAsset *binding_asset =", ";",
                              "resource->Borrow(texture_manager)"),
              "MT-2 实体级来源必须现场借用");
        Check(SegmentContains(collect_cpp, "const scene::TextureAsset *binding_asset =", ";",
                              "ResolveTextureAssetByResourceId(binding.resource_id.c_str())"),
              "MT-2 配方级来源必须按资源身份现场解析 Scene 句柄");
    }
}//namespace

int main(int, char **)
{
    AnsiString recipe_hdr;
    AnsiString side_hdr;
    AnsiString collect_cpp;

    if (!ReadSource(OS_TEXT("inc/hgl/mtl/MaterialRecipe.h"), recipe_hdr)
        || !ReadSource(OS_TEXT("inc/hgl/ecs/support/material/MaterialAuthoringSideTable.h"), side_hdr)
        || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollect_Materialize.cpp"), collect_cpp))
    {
        GLogError(u8"TestMaterialTextureHandles: 读取源文件失败");
        return 9;
    }

    g_phase = 1; TestHandlesSurviveAndFailClosed();
    g_phase = 2; TestNoStoredPointers(recipe_hdr, side_hdr, collect_cpp);

    if (g_failed == 0)
    {
        GLogInfo(u8"TestMaterialTextureHandles 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestMaterialTextureHandles 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    {
        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestMaterialTextureHandles.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
    }

    return g_phase;
}
