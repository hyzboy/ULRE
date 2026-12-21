// TestMaterialTextureHandles.cpp —— rh4-material-textures：材质纹理只存句柄
//
// 背景：材质纹理有两条来源 —— 配方级 `RecipeTextureBinding::texture`（材质原型固有）
// 与实体级 `MaterialTextureAuthoringResource::texture`（同名覆盖）。两者都必须是
// **跨帧身份**（`TextureHandle`），指针只能在原点 `ResolveTextureAsset()` 借用。
// 一旦把解析结果缓存进结构体，纹理表释放/换代后就是悬垂指针；而句柄会确定性失效。
//
// T3a 已把这条约定落进代码，本测试把它固化成可执行验收：
//   MT-1 行为：句柄进配方/旁表后仍解析到同一资产；管理器 Release 后同一句柄
//        解析失败（fail-closed），结构体本身仍可安全调用
//   MT-2 契约：两个结构体都不含纹理裸指针字段；AddTexture 只读借用资产的派生字段；
//        收集路径在两条来源上都是现场借用，不缓存指针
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

    // ── MT-1 行为：句柄跨表存活，Release 后 fail-closed ────────────────────
    void TestHandlesSurviveAndFailClosed()
    {
        scene::TextureManager manager(nullptr);

        const TextureHandle handle =
            manager.CreateTextureAsset(OS_TEXT("material-tex-test.Tex2D"), false);
        Check(handle.IsValid(), "MT-1 前置：纹理句柄必须有效");

        scene::TextureAsset *asset = manager.ResolveTextureAsset(handle);
        Check(asset != nullptr, "MT-1 前置：句柄必须能解析到资产");

        // RecipeTextureBinding 只存句柄：走 AddTexture（借用资产仅用于推导身份）
        ::hgl::mtl::MaterialRecipe recipe;
        recipe.recipe_name = "material-tex-test";

        Check(recipe.AddTexture("base_color", handle, asset, true, 0),
              "MT-1 句柄必须能进配方");

        Check(1 == static_cast<int>(recipe.textures.size()), "MT-1 配方必须恰好一条绑定");
        Check(recipe.textures[0].texture == handle, "MT-1 配方存的是句柄本身（不是新身份）");
        Check(!recipe.textures[0].resource_id.empty(), "MT-1 身份必须由句柄资产推导出来");

        // 实体级旁表资源：同一句柄
        ecs::MaterialTextureAuthoringResource authoring;
        authoring.texture = handle;
        authoring.required = true;

        Check(authoring.Borrow(&manager) == asset, "MT-1 旁表借用解析到同一资产");
        Check(authoring.HasSource(&manager), "MT-1 旁表必须能表达「有来源」");

        // 表释放后：句柄确定性失效，借用返回 nullptr（不得悬垂）
        manager.Release();

        Check(manager.ResolveTextureAsset(handle) == nullptr,
              "MT-1 表释放后句柄必须解析失败");
        Check(authoring.Borrow(&manager) == nullptr,
              "MT-1 表释放后旁表借用必须 fail-closed 而不是返回旧指针");
        Check(!authoring.HasSource(&manager), "MT-1 表释放后不得再声称有来源");
        Check(recipe.textures[0].texture == handle,
              "MT-1 表释放不得改写配方里已登记的身份");
    }

    // ── MT-2 契约：结构体不含裸指针，借用只在现场 ──────────────────────────
    void TestNoStoredPointers(const AnsiString &recipe_hdr, const AnsiString &side_hdr,
                              const AnsiString &collect_cpp)
    {
        // 配方绑定：只允许句柄 + 纯输入字段（该结构体内没有函数，可严格断言）
        Check(SegmentContainsNot(recipe_hdr, "struct RecipeTextureBinding", "};",
                                 "Texture2D *"),
              "MT-2 配方绑定不得含 Texture2D 指针成员");
        Check(SegmentContainsNot(recipe_hdr, "struct RecipeTextureBinding", "};",
                                 "TextureAsset *"),
              "MT-2 配方绑定不得缓存 TextureAsset 指针成员");
        Check(SegmentContains(recipe_hdr, "struct RecipeTextureBinding", "};",
                              "hgl::TextureHandle texture;"),
              "MT-2 配方绑定必须存 TextureHandle");

        // 旁表资源：指针只允许作为 const 访问器的**瞬时返回值**，不得成为成员。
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

        // AddTexture：借用资产只用于推导身份与派生字段
        Check(SegmentContains(recipe_hdr, "inline bool MaterialRecipe::AddTexture(", "\n    }",
                              "borrowed_asset->GetResourceId()"),
              "MT-2 AddTexture 只从借用资产读身份");
        Check(SegmentContainsNot(recipe_hdr, "inline bool MaterialRecipe::AddTexture(", "\n    }",
                                 "binding.texture = borrowed_asset"),
              "MT-2 AddTexture 不得把借用资产写进绑定");

        // 收集路径：两条来源都必须现场借用
        Check(SegmentContains(collect_cpp, "const scene::TextureAsset *binding_asset =", ";",
                              "resource->Borrow(texture_manager)"),
              "MT-2 实体级来源必须现场借用");
        Check(SegmentContains(collect_cpp, "const scene::TextureAsset *binding_asset =", ";",
                              "ResolveTextureAsset(binding.texture)"),
              "MT-2 配方级来源必须现场解析句柄");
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
