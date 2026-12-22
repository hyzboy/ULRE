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
// rh4-recipe-owner 验收（R 系列，真实注册链路，纯 CPU）：
//   R1 注册往返：登记 → 句柄 → 解析回同一资产；配方反查与资产反查一致。
//   R2 失败回滚：坏 TOML 不留半登记；重名拒绝不增表、不影响原句柄。
//   R3 关闭/重建：`Clear()` 使旧句柄失效；同名重建发新世代身份，旧句柄仍死。
//   R4 跨域失效：另一注册表（即使同名配方）解析本表句柄必须 fail-closed。
//   R5 失败摘除：`FinalizePending` 摘掉悬空配方时其已发句柄必须同步失效。
//   R6 异步在途次序：解析在途时 `Clear()`，随后 Pump 的落地是**新注册**，
//      不得复活旧句柄（清查缺口「Clear 与在途解析次序未验证」的闭环）。
//
// 运行：`TestMaterialRecipeHandleLifecycle`，退出码 0 = 全部通过。

#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/MaterialAsyncCompile.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/time/Time.h>

#include <cstring>
#include <type_traits>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::scene;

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
        ::hgl::mtl::MaterialRecipeRegistry registry;

        Check(0 == registry.GetCount(), "P2-4 新注册表必须为空");

        const MaterialRecipeHandle made_up = MaterialRecipeHandle::Make(0x7FFFFFFF, MaterialRecipeHandle::SlotRef{0, 1});
        Check(nullptr == registry.Resolve(made_up), "P2-4 空表必须拒绝解析");
        Check(1u == registry.GetHandleStats().stale_resolve_count, "P2-4 失败解析必须计入拦截");

        Check(!registry.HandleOf(nullptr).IsValid(), "P2-4 空指针反查必须无效");
        Check(!registry.HandleOf(reinterpret_cast<const ::hgl::mtl::MaterialRecipeAsset *>(0x1)).IsValid(),
              "P2-4 表外资产反查必须无效");
        Check(!registry.HandleOfRecipe(nullptr).IsValid(), "P2-4 空配方反查必须无效");
        Check(!registry.HandleOfRecipe(reinterpret_cast<const ::hgl::mtl::MaterialRecipe *>(0x1)).IsValid(),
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
        ::hgl::mtl::MaterialRecipe inline_recipe;

        PrimitiveVariant variant;
        variant.material_recipe = &inline_recipe;
        variant.purpose = PrimitiveVariantPurpose::Surface;

        Check(!variant.recipe_handle.IsValid(), "P2-4 内联配方不得凭空产生句柄（装配方才会填）");
        Check(variant.IsValid(), "P2-4 有内联配方的变体仍是有效变体");
    }

    // ── R 系列：真实注册链路的所有权验收 ─────────────────────────────────

    constexpr char kOwnerRecipe[] =
        "schema = 1\n"
        "name = \"Owner.Base\"\n"
        "domain = \"UnlitTexture\"\n"
        "\n"
        "[render_state]\n"
        "alpha_cutoff = 0.5\n"
        "\n"
        "[[textures]]\n"
        "name = \"base_color\"\n"
        "asset = \"res/image/owner.Tex2D\"\n"
        "layer = 2\n";

    constexpr char kOwnerBroken[] =
        "schema = 1\n"
        "name = \n"
        "domain = \"UnlitTexture\"\n";

    constexpr char kOwnerOrphan[] =
        "schema = 1\n"
        "name = \"Owner.Orphan\"\n"
        "parent = \"rcp:@Owner.Nonexistent\"\n";

    bool RegisterOwnerRecipe(::hgl::mtl::MaterialRecipeRegistry &registry,
                             hgl::scene::TextureManager &tm)
    {
        return registry.RegisterRecipeSource(OS_TEXT("owner-test"),
                                             kOwnerRecipe,
                                             static_cast<int>(strlen(kOwnerRecipe)),
                                             &tm);
    }

    // ── R1：注册往返 ─────────────────────────────────────────────────────
    void TestRegistrationRoundTrip()
    {
        hgl::scene::TextureManager tm(nullptr);
        ::hgl::mtl::MaterialRecipeRegistry registry;

        Check(RegisterOwnerRecipe(registry, tm), "R1 合法配方注册成功");

        const ::hgl::mtl::MaterialRecipeAsset *asset = registry.FindAssetByName("Owner.Base");
        Check(asset && asset->IsReady(), "R1 注册后配方就绪");

        const MaterialRecipeHandle handle = registry.HandleOf(asset);
        Check(handle.IsValid(), "R1 登记资产必须发出有效句柄");
        Check(registry.Resolve(handle) == asset, "R1 句柄必须解析回同一资产");
        Check(registry.HandleOfRecipe(&asset->GetRecipe()) == handle,
              "R1 配方反查与资产反查必须一致");
        Check(0u == registry.GetHandleStats().stale_resolve_count, "R1 正常解析不得计入拦截");

        tm.Release();
    }

    // ── R2：失败回滚 ─────────────────────────────────────────────────────
    void TestFailureRollback()
    {
        hgl::scene::TextureManager tm(nullptr);
        ::hgl::mtl::MaterialRecipeRegistry registry;

        Check(!registry.RegisterRecipeSource(OS_TEXT("owner-broken"),
                                             kOwnerBroken,
                                             static_cast<int>(strlen(kOwnerBroken)),
                                             &tm),
              "R2 坏 TOML 必须拒绝");
        Check(0 == registry.GetCount(), "R2 解析失败不得留下半登记");

        Check(RegisterOwnerRecipe(registry, tm), "R2 合法配方注册成功");
        const ::hgl::mtl::MaterialRecipeAsset *asset = registry.FindAssetByName("Owner.Base");
        const MaterialRecipeHandle handle = registry.HandleOf(asset);

        AnsiString out_name;
        Check(!registry.RegisterRecipeSource(OS_TEXT("owner-dup"),
                                             kOwnerRecipe,
                                             static_cast<int>(strlen(kOwnerRecipe)),
                                             &tm,
                                             &out_name),
              "R2 重名必须拒绝");
        Check(out_name == "Owner.Base", "R2 重名拒绝须回填已存在的名字");
        Check(1 == registry.GetCount(), "R2 重名不得增表");
        Check(registry.Resolve(handle) == asset, "R2 重名拒绝不得影响原句柄");

        tm.Release();
    }

    // ── R3：关闭 / 重建 ──────────────────────────────────────────────────
    void TestClearAndRebuild()
    {
        hgl::scene::TextureManager tm(nullptr);
        ::hgl::mtl::MaterialRecipeRegistry registry;

        Check(RegisterOwnerRecipe(registry, tm), "R3 首次注册成功");
        const MaterialRecipeHandle old_handle =
            registry.HandleOf(registry.FindAssetByName("Owner.Base"));
        Check(old_handle.IsValid(), "R3 首次注册发出句柄");

        registry.Clear();
        Check(0 == registry.GetCount(), "R3 Clear 后表为空");
        Check(nullptr == registry.Resolve(old_handle), "R3 Clear 必须使旧句柄失效");
        Check(registry.GetHandleStats().stale_resolve_count >= 1u, "R3 失效解析必须计入拦截");

        Check(RegisterOwnerRecipe(registry, tm), "R3 同名重建成功");
        const ::hgl::mtl::MaterialRecipeAsset *asset = registry.FindAssetByName("Owner.Base");
        const MaterialRecipeHandle new_handle = registry.HandleOf(asset);
        Check(new_handle.IsValid(), "R3 重建必须发出新句柄");
        Check(registry.Resolve(new_handle) == asset, "R3 新句柄解析回重建资产");
        Check(new_handle != old_handle, "R3 重建不得复用旧世代身份");
        Check(nullptr == registry.Resolve(old_handle), "R3 重建后旧句柄仍然失效");

        tm.Release();
    }

    // ── R4：跨域失效 ─────────────────────────────────────────────────────
    void TestCrossRegistryFailClosed()
    {
        hgl::scene::TextureManager tm(nullptr);
        ::hgl::mtl::MaterialRecipeRegistry registry_a;
        ::hgl::mtl::MaterialRecipeRegistry registry_b;

        Check(RegisterOwnerRecipe(registry_a, tm), "R4 表 A 注册成功");
        const MaterialRecipeHandle handle_a =
            registry_a.HandleOf(registry_a.FindAssetByName("Owner.Base"));

        Check(nullptr == registry_b.Resolve(handle_a), "R4 空表 B 必须拒绝表 A 的句柄");
        Check(1u == registry_b.GetHandleStats().stale_resolve_count, "R4 跨表解析须计入拦截");

        // 即使 B 里有同名配方，A 的身份也不得命中 B 的对象
        Check(RegisterOwnerRecipe(registry_b, tm), "R4 表 B 同名注册成功");
        Check(nullptr == registry_b.Resolve(handle_a), "R4 同名不得让跨表句柄命中");
        const ::hgl::mtl::MaterialRecipeAsset *asset_b = registry_b.FindAssetByName("Owner.Base");
        Check(registry_b.Resolve(registry_b.HandleOf(asset_b)) == asset_b,
              "R4 表 B 自己的句柄必须正常解析");

        tm.Release();
    }

    // ── R5：失败摘除同步失效句柄 ─────────────────────────────────────────
    void TestFinalizeInvalidatesHandle()
    {
        hgl::scene::TextureManager tm(nullptr);
        ::hgl::mtl::MaterialRecipeRegistry registry;

        Check(registry.RegisterRecipeSource(OS_TEXT("owner-orphan"),
                                            kOwnerOrphan,
                                            static_cast<int>(strlen(kOwnerOrphan)),
                                            &tm),
              "R5 父缺失时注册仍先登记");
        const ::hgl::mtl::MaterialRecipeAsset *asset = registry.FindAssetByName("Owner.Orphan");
        Check(asset != nullptr, "R5 等待态资产在表内");
        const MaterialRecipeHandle handle = registry.HandleOf(asset);
        Check(handle.IsValid(), "R5 等待态也已发出句柄（两阶段登记先于解析推进）");

        Check(1 == registry.FinalizePending(), "R5 收尾判定父缺失");
        Check(0 == registry.GetCount(), "R5 悬空配方被摘掉");
        Check(nullptr == registry.Resolve(handle), "R5 摘除必须同步失效已发句柄");

        // Clear 直接清掉等待态记录也不得留下可解析的句柄
        Check(registry.RegisterRecipeSource(OS_TEXT("owner-orphan-2"),
                                            kOwnerOrphan,
                                            static_cast<int>(strlen(kOwnerOrphan)),
                                            &tm),
              "R5 再次登记等待态配方");
        const MaterialRecipeHandle handle2 =
            registry.HandleOf(registry.FindAssetByName("Owner.Orphan"));
        registry.Clear();
        Check(nullptr == registry.Resolve(handle2), "R5 Clear 使等待态句柄失效");
        Check(0 == registry.FinalizePending(), "R5 Clear 后收尾无悬空");

        tm.Release();
    }

    // ── R6：异步在途结果 vs Clear 的次序 ─────────────────────────────────
    void TestAsyncInflightVersusClear()
    {
        hgl::asset::AssetCPUTaskPool pool;
        Check(pool.Start(1), "R6 任务池启动");

        ::hgl::mtl::MaterialAsyncCompiler compiler;
        Check(compiler.Attach(&pool), "R6 编译器挂接");

        hgl::scene::TextureManager tm(nullptr);
        ::hgl::mtl::MaterialRecipeRegistry registry;

        // 先同步注册同名配方，拿到旧身份
        Check(RegisterOwnerRecipe(registry, tm), "R6 同步注册成功");
        const MaterialRecipeHandle old_handle =
            registry.HandleOf(registry.FindAssetByName("Owner.Base"));

        // 异步投递同名配方：此刻落地会因重名被拒，但我们在 Pump 之前 Clear，
        // 于是它应当作为**新注册**落地，而不是回写旧对象。
        Check(compiler.SubmitRecipeSource(OS_TEXT("owner-async"),
                                          kOwnerRecipe,
                                          static_cast<int>(strlen(kOwnerRecipe))),
              "R6 异步投递成功");

        // 让工作线程把解析跑完（不 Pump，成品留在 inbox）；解析是微秒级，
        // 100ms 足够。即使没跑完，下面的 Pump 循环也会等到它完成。
        hgl::SleepSecond(0.1);

        registry.Clear();
        Check(nullptr == registry.Resolve(old_handle), "R6 Clear 后旧句柄失效");

        int committed = 0;
        for (int i = 0; i < 5000 && !compiler.IsIdle(); ++i)
        {
            committed += compiler.Pump(&registry, nullptr, &tm);
            hgl::SleepSecond(0.001);
        }
        committed += compiler.Pump(&registry, nullptr, &tm);
        Check(compiler.IsIdle(), "R6 在途任务全部结算");
        Check(1 == committed, "R6 Clear 之后在途结果恰好提交一次");
        Check(1 == registry.GetCount(), "R6 落地是新注册而非回写旧对象");

        const ::hgl::mtl::MaterialRecipeAsset *asset = registry.FindAssetByName("Owner.Base");
        Check(asset && asset->IsReady(), "R6 落地配方就绪");
        const MaterialRecipeHandle new_handle = registry.HandleOf(asset);
        Check(new_handle.IsValid() && registry.Resolve(new_handle) == asset,
              "R6 新身份正常解析");
        Check(new_handle != old_handle, "R6 落地不得复用旧世代身份");
        Check(nullptr == registry.Resolve(old_handle), "R6 在途落地不得复活旧句柄");

        tm.Release();
        Check(compiler.Detach(), "R6 空闲后摘除");
        pool.Stop();
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialRecipeHandleLifecycle"));

    TestEmptyRegistry();
    TestVariantEqualityIncludesHandle();
    TestInlineRecipeKeepsNoHandle();

    TestRegistrationRoundTrip();
    TestFailureRollback();
    TestClearAndRebuild();
    TestCrossRegistryFailClosed();
    TestFinalizeInvalidatesHandle();
    TestAsyncInflightVersusClear();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestMaterialRecipeHandleLifecycle: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestMaterialRecipeHandleLifecycle: %d 项全部通过 ===", g_passed);
    return 0;
}
