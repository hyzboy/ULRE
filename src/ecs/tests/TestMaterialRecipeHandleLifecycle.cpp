// TestMaterialRecipeHandleLifecycle.cpp —— P2-4：材质配方的代际身份
//
// 配方指针过去被 `PrimitiveVariant` 跨帧持有；`MaterialRecipeRegistry::Clear()`
// 或摘除失败记录之后它就悬空。本步给配方加上代际句柄：
//   · 注册表来源的配方 ⇒ 句柄是权威身份，失效后解析为 nullptr（消费方 fail-closed）；
//   · 内联/调用方自持配方 ⇒ 句柄无效，沿用改造前的借用语义（逐字不变）。
//
// 判据：
//   M1 结构契约（编译期）：`PrimitiveVariant` 的额外身份字段是 `MaterialRecipeHandle`。
//   M2 空表：任何句柄都解析失败，且计入失配拦截。
//   M3 反查：空指针 / 表外资产都返回无效句柄。
//   M4 变体等值性把 handle 纳入比较（否则"换了配方但指针巧合相同"会被判等）。
//   M5 `Clear()` 在空表上安全（关闭路径会走到）。
//
// 运行：`TestMaterialRecipeHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/graph/asset/PrimitiveAsset.h>
#include <hgl/mtl/MaterialRecipeRegistry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <type_traits>

using namespace hgl;
using namespace hgl::graph;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestMaterialRecipeHandleLifecycle 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── M1 结构契约（编译期）─────────────────────────────────────────────
    static_assert(std::is_same_v<decltype(PrimitiveVariant::recipe_handle), MaterialRecipeHandle>,
                  "P2-4 PrimitiveVariant 的配方身份必须是 MaterialRecipeHandle");

    static_assert(!std::is_pointer_v<decltype(PrimitiveVariant::recipe_handle)>,
                  "P2-4 配方身份不得是裸指针");

    static_assert(MaterialRecipeHandle::Kind == ResourceKind::MaterialRecipe,
                  "P2-4 MaterialRecipeHandle 的 kind 必须是 MaterialRecipe");

    // ── M2/M3/M5：空表语义 ───────────────────────────────────────────────
    void TestEmptyRegistry()
    {
        mtl::MaterialRecipeRegistry registry;

        Check(0 == registry.GetCount(), "P2-4 新注册表必须为空");

        const MaterialRecipeHandle made_up = MaterialRecipeHandle::Make(0x7FFFFFFF, MaterialRecipeHandle::SlotRef{0, 1});
        Check(nullptr == registry.Resolve(made_up), "P2-4 空表必须拒绝解析");
        Check(1u == registry.GetHandleStats().stale_resolve_count, "P2-4 失败解析必须计入拦截");

        Check(!registry.HandleOf(nullptr).IsValid(), "P2-4 空指针反查必须无效");
        Check(!registry.HandleOf(reinterpret_cast<const mtl::MaterialRecipeAsset *>(0x1)).IsValid(),
              "P2-4 表外资产反查必须无效");
        Check(!registry.HandleOfRecipe(nullptr).IsValid(), "P2-4 空配方反查必须无效");
        Check(!registry.HandleOfRecipe(reinterpret_cast<const mtl::MaterialRecipe *>(0x1)).IsValid(),
              "P2-4 表外配方反查必须无效");

        registry.Clear(); // 空表 Clear 必须安全
        Check(0 == registry.GetCount(), "P2-4 空表 Clear 后仍为空");
    }

    // ── M4：变体等值性纳入 handle ────────────────────────────────────────
    void TestVariantEqualityIncludesHandle()
    {
        PrimitiveVariant a;
        PrimitiveVariant b;

        a.purpose = b.purpose = PrimitiveVariantPurpose::Surface;
        Check(a == b, "P2-4 两个空变体必须相等");

        b.recipe_handle = MaterialRecipeHandle::Make(0x7FFFFFFF, MaterialRecipeHandle::SlotRef{1, 1});
        Check(a != b, "P2-4 仅句柄不同必须判为不等（否则换配方会被误判为同一个）");

        a.recipe_handle = b.recipe_handle;
        Check(a == b, "P2-4 句柄相同时必须相等");
    }

    // ── 内联配方路径：不产生句柄，语义不变 ───────────────────────────────
    void TestInlineRecipeKeepsNoHandle()
    {
        mtl::MaterialRecipe inline_recipe;

        PrimitiveVariant variant;
        variant.material_recipe = &inline_recipe;
        variant.purpose = PrimitiveVariantPurpose::Surface;

        Check(!variant.recipe_handle.IsValid(), "P2-4 内联配方不得凭空产生句柄（装配方才会填）");
        Check(variant.IsValid(), "P2-4 有内联配方的变体仍是有效变体");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialRecipeHandleLifecycle"));

    TestEmptyRegistry();
    TestVariantEqualityIncludesHandle();
    TestInlineRecipeKeepsNoHandle();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestMaterialRecipeHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestMaterialRecipeHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
