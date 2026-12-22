/**
 * TestMaterialRecipeLifecycle —— c41-material-recipe：配方资产的**身份级退休**与消费者份额。
 *
 * ── 接入前缺什么 ────────────────────────────────────────────────────────────
 *
 * `MaterialRecipeRegistry` 早已具备代际句柄（`GenerationalSlotMap` + 独立注册域）、
 * 借用（`ResourceBorrow`）、三态释放。但它只有两个出口：`Clear()`（清表重置）与
 * 析构里的 `CloseAll()` —— 都是**整表**语义。运行期「淘汰一份配方」只能整表重来，
 * 而且没有任何东西能回答「还有消费者在用它」。
 *
 * 本步只补这两点（与 `FontSourceCache` / `BufferManager` 同一形状）：
 *   · `ResourceRetireBook<MaterialRecipeTag>`：单资产退休的准入权威；
 *   · `ResourceHolderRegistry<MaterialRecipeTag>`：消费者份额 + 最后归还钩子。
 *
 * ── 刻意**没有**做的事（写在这里防止后来者误加）──────────────────────────────
 *
 * 配方与纹理之间**没有**份额关系。配方绑定存的是 `TextureHandle`（身份），按设计
 * 不驻留：`AreTexturesResident()` + `TextureStreamingSystem` 共同保证「句柄在、
 * 纹理可被驱逐后再加载」。若给纹理加份额，会把每条配方引用过的纹理全部钉死在
 * 显存里，直接破坏异步流送与驱逐。这一层是身份引用，不是份额。
 *
 * 运行：`TestMaterialRecipeLifecycle`（仓库根），退出码 0 = 全部通过。
 */

#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using namespace hgl::mtl;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[MRL] 失败: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        const char *begin = std::strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = std::strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return std::strstr(segment.c_str(), needle) != nullptr;
    }

    bool OrderedBefore(const AnsiString &src, const char *first, const char *second)
    {
        const char *a = std::strstr(src.c_str(), first);
        if (!a)
            return false;

        const char *b = std::strstr(src.c_str(), second);
        return b && a < b;
    }

    /// 从 `begin_needle` 起到**文件结尾**内判断先后（用于最后一个成员函数）。
    bool TailOrdered(const AnsiString &src, const char *begin_needle,
                     const char *first, const char *second)
    {
        const char *begin = std::strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *a = std::strstr(begin, first);
        if (!a)
            return false;

        const char *b = std::strstr(begin, second);
        return b && a < b;
    }

    /// 最小合法配方（无纹理 ⇒ 不需要真实纹理管理器也能 Ready）。
    constexpr char kRecipe[] =
        "schema = 1\n"
        "name = \"MRL.Base\"\n"
        "domain = \"UnlitTexture\"\n"
        "\n"
        "[render_state]\n"
        "alpha_cutoff = 0.5\n";

    bool RegisterRecipe(MaterialRecipeRegistry &registry,
                        hgl::scene::TextureManager &tm,
                        MaterialRecipeHandle &out_handle)
    {
        if (!registry.RegisterRecipeSource(OS_TEXT("mrl-test"),
                                           kRecipe,
                                           static_cast<int>(std::strlen(kRecipe)),
                                           &tm))
            return false;

        const MaterialRecipeAsset *asset = registry.FindAssetByName("MRL.Base");

        if (!asset)
            return false;

        out_handle = registry.HandleOf(asset);
        return out_handle.IsValid();
    }

    // ── MR-1：有在世份额 ⇒ 退休必须等待 ────────────────────────────────────
    void TestSharesBlockRetirement()
    {
        hgl::scene::TextureManager tm(nullptr);
        MaterialRecipeRegistry registry;
        ResourceHolderRegistry<MaterialRecipeTag> holders;

        registry.SetHolders(&holders);

        MaterialRecipeHandle handle;
        if (!Check(RegisterRecipe(registry, tm, handle), "MR-1 前置：配方必须注册成功"))
            return;

        ResourceHolderShare<MaterialRecipeTag> share;

        if (!Check(registry.AcquireShare(handle, share), "MR-1 必须能取得份额"))
            return;

        Check(registry.HasShares(handle), "MR-1 有份额时 HasShares 必须为真");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MR-1 退休请求必须被受理（受理只关准入，不等于已销毁）");

        Check(registry.IsClosing(handle), "MR-1 受理后身份必须处于 Closing");
        Check(registry.PumpRetirement() == 0,
              "MR-1 仍有在世份额时泵动不得退休");
        Check(registry.Resolve(handle) != nullptr,
              "MR-1 等待期间资产必须仍可解析（不得提前失效）");
        Check(registry.GetCount() == 1, "MR-1 等待期间表项数不得变化");

        // 最后一份归还 ⇒ 钩子重新受理（已 Closing 时直接确认）⇒ 下一次泵动退休。
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "MR-1 归还最后一份必须可判定");
        Check(registry.PumpRetirement() == 1,
              "MR-1 份额归零后泵动必须真正退休");

        Check(registry.Resolve(handle) == nullptr, "MR-1 退休后句柄必须解析失败");
        Check(registry.GetCount() == 0, "MR-1 退休后表项必须摘除");
        Check(registry.PendingRetirementCount() == 0, "MR-1 退休后不得残留待退休记录");

        tm.Release();
    }

    // ── MR-2：无份额 ⇒ 一次泵动即退休 ──────────────────────────────────────
    void TestRetirementWithoutShares()
    {
        hgl::scene::TextureManager tm(nullptr);
        MaterialRecipeRegistry registry;
        ResourceHolderRegistry<MaterialRecipeTag> holders;

        registry.SetHolders(&holders);

        MaterialRecipeHandle handle;
        if (!Check(RegisterRecipe(registry, tm, handle), "MR-2 前置：配方必须注册成功"))
            return;

        Check(!registry.HasShares(handle), "MR-2 未发行份额时 HasShares 必须为假");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MR-2 退休请求必须被受理");
        Check(registry.PumpRetirement() == 1, "MR-2 无份额时泵动必须一次退休到位");
        Check(registry.Resolve(handle) == nullptr, "MR-2 退休后句柄必须解析失败");

        // 幂等：重复泵动不得重复退休。
        Check(registry.PumpRetirement() == 0, "MR-2 重复泵动不得再退休任何记录");

        tm.Release();
    }

    // ── MR-3：未注入份额注册表时，退休走同一条路（份额门自动放行）──────────
    void TestRetirementWithoutRegistry()
    {
        hgl::scene::TextureManager tm(nullptr);
        MaterialRecipeRegistry registry;

        MaterialRecipeHandle handle;
        if (!Check(RegisterRecipe(registry, tm, handle), "MR-3 前置：配方必须注册成功"))
            return;

        ResourceHolderShare<MaterialRecipeTag> share;
        Check(!registry.AcquireShare(handle, share),
              "MR-3 未注入份额注册表时必须拒绝发行（fail-closed）");
        Check(!share.IsValid(), "MR-3 被拒的发行不得交付有效份额");
        Check(!registry.HasShares(handle),
              "MR-3 未注入注册表时 HasShares 必须为假（不声称有证据）");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MR-3 退休请求必须被受理");
        Check(registry.PumpRetirement() == 1, "MR-3 泵动必须退休");

        tm.Release();
    }

    // ── MR-4：Clear() 之后份额必须失效，且在世计数归零（不得泄漏容量）──────
    void TestClearInvalidatesShares()
    {
        hgl::scene::TextureManager tm(nullptr);
        MaterialRecipeRegistry registry;
        ResourceHolderRegistry<MaterialRecipeTag> holders;

        registry.SetHolders(&holders);

        MaterialRecipeHandle handle;
        if (!Check(RegisterRecipe(registry, tm, handle), "MR-4 前置：配方必须注册成功"))
            return;

        ResourceHolderShare<MaterialRecipeTag> share;

        if (!Check(registry.AcquireShare(handle, share), "MR-4 必须能取得份额"))
            return;

        Check(holders.LiveShareCount() == 1, "MR-4 前置：在世份额必须为 1");

        // R2-b：整体清理与单条退休共用同一份额门 —— 持份额时 Clear 必须被拒绝。
        Check(!registry.Clear(), "MR-4 持份额时 Clear 必须被拒绝");
        Check(registry.Resolve(handle) != nullptr, "MR-4 拒绝后句柄必须仍可解析");
        Check(holders.HasAny(handle), "MR-4 拒绝后份额记录不得被作废");

        share.Release();

        Check(holders.LiveShareCount() == 0, "MR-4 归还后份额必须归零");

        Check(registry.Clear(), "MR-4 归还后 Clear 必须被受理");
        Check(registry.Resolve(handle) == nullptr, "MR-4 Clear 后句柄必须解析失败");
        Check(!holders.HasAny(handle),
              "MR-4 Clear 后份额记录必须已被作废（不得等到容量耗尽）");
        Check(holders.LiveShareCount() == 0,
              "MR-4 Clear 后作废份额必须使在世计数归零");
        Check(!registry.HasShares(handle), "MR-4 Clear 后不得再报有份额");

        tm.Release();
    }

    // ── MR-5：无效/未受理的退休请求必须 fail-closed ────────────────────────
    void TestRejectsInvalidRequests()
    {
        hgl::scene::TextureManager tm(nullptr);
        MaterialRecipeRegistry registry;

        Check(registry.RequestRelease(MaterialRecipeHandle()) == RetireAcceptStatus::RejectedInvalid,
              "MR-5 无效句柄必须拒绝受理");

        MaterialRecipeHandle handle;
        if (!Check(RegisterRecipe(registry, tm, handle), "MR-5 前置：配方必须注册成功"))
            return;

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MR-5 首次受理必须成功");

        // 已受理的身份再请求：必须是 AlreadyPending（幂等），不能重复记账。
        const RetireAcceptStatus again = registry.RequestRelease(handle);
        Check(again == RetireAcceptStatus::AlreadyPending,
              "MR-5 重复请求必须报 AlreadyPending（幂等、不重复记账）");

        registry.PumpRetirement();

        // 已退休的身份再请求 ⇒ 无效（身份已死，不是「待退休」）。
        Check(registry.RequestRelease(handle) == RetireAcceptStatus::RejectedInvalid,
              "MR-5 已退休身份再请求必须判为无效（不得留下永远无法执行的记录）");

        tm.Release();
    }

    // ── MR-9：无退休意图的最后归还不得销毁资产（fix-last-return-intent）───
    void TestLastReturnWithoutIntent()
    {
        hgl::scene::TextureManager tm(nullptr);
        MaterialRecipeRegistry registry;
        ResourceHolderRegistry<MaterialRecipeTag> holders;

        registry.SetHolders(&holders);

        MaterialRecipeHandle handle;
        if (!Check(RegisterRecipe(registry, tm, handle), "MR-9 前置：配方必须注册成功"))
            return;

        ResourceHolderShare<MaterialRecipeTag> share;
        if (!Check(registry.AcquireShare(handle, share), "MR-9 前置：份额必须发行成功"))
            return;

        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "MR-9 无钩子时最后一份归还必须报 ReleasedLast");
        Check(holders.HasPendingReturn(handle),
              "MR-9 归零必须留下待交接占位（责任不得凭空消失）");

        Check(registry.PumpRetirement() == 0,
              "MR-9 没有退休意图时泵动不得销毁任何配方");
        Check(registry.Resolve(handle) != nullptr,
              "MR-9 归零后的配方必须仍可解析");
        Check(holders.PendingReturnCount() == 0,
              "MR-9 泵动必须撤销无退休意图的占位");

        ResourceHolderShare<MaterialRecipeTag> again;
        Check(registry.AcquireShare(handle, again),
              "MR-9 撤销占位后必须能重新发行份额");

        Check(registry.RequestRelease(handle) == RetireAcceptStatus::Accepted,
              "MR-9 显式退休请求必须被受理");
        again.Release();
        Check(registry.PumpRetirement() == 1,
              "MR-9 有退休意图时份额归零后泵动必须退休");
        Check(registry.Resolve(handle) == nullptr,
              "MR-9 退休后句柄必须解析失败");

        tm.Release();
    }

    // ── MR-C：源码契约 ────────────────────────────────────────────────────
    void TestSourceContract()
    {
        AnsiString hdr, cpp;

        if (!Check(ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/MaterialRecipeRegistry.h"), hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/assets/MaterialRecipeRegistry.cpp"), cpp),
                   "MR-C0 必须能读到配方注册表源码（cwd = 仓库根）"))
            return;

        Check(hdr.Contains("ResourceRetireBook<MaterialRecipeTag> recipe_book_"),
              "MR-C1 注册表必须持有身份级退休簿");

        Check(hdr.Contains("ResourceHolderRegistry<MaterialRecipeTag> *recipe_holders_"),
              "MR-C2 注册表必须持有份额注册表的非拥有指针");

        // 声明序即寿命序：图必须比簿活得久（簿按引用绑定图）。
        Check(OrderedBefore(hdr, "ResourceDependencyGraph             recipe_graph_",
                            "ResourceRetireBook<MaterialRecipeTag> recipe_book_"),
              "MR-C3 依赖图必须先于退休簿声明（退休簿按引用绑定它）");

        Check(SegmentContains(hdr, "RetireAcceptStatus RequestRelease(",
                              "uint32 PumpRetirement()", "recipe_book_.Request(handle)"),
              "MR-C4 退休请求必须交给退休簿（不得就地销毁）");

        Check(SegmentContains(hdr, "RetireAcceptStatus RequestRelease(",
                              "uint32 PumpRetirement()", "recipe_book_bound_"),
              "MR-C5 无准入权威时必须 fail-closed 拒绝受理");

        Check(SegmentContains(cpp, "RetireExecuteStatus MaterialRecipeRegistry::OnExecuteRetirement(",
                              "\n    void MaterialRecipeRegistry::DetachFromFiles(",
                              "HasShares(handle)"),
              "MR-C6 退休执行器必须先判份额（有份额就等待，不得销毁）");

        Check(SegmentContains(cpp, "RetireExecuteStatus MaterialRecipeRegistry::OnExecuteRetirement(",
                              "\n    void MaterialRecipeRegistry::DetachFromFiles(",
                              "DetachFromFiles("),
              "MR-C7 物理销毁前必须先从拥有型数组摘除所有权（责任唯一）");

        // ── 最后归还的语义（fix-last-return-intent）────────────────────────────
        Check(!SegmentContains(hdr, "void SetHolders(",
                              "bool HasShares(", "SetLastReturnHook("),
              "MR-C8 注入份额注册表不得安装「归零即退休」的最后归还钩子");

        Check(SegmentContains(hdr, "bool AcquireShare(",
                              "bool IsClosing(", "WithdrawPendingReturn(handle)"),
              "MR-C8b 无退休意图的待交接占位必须在发行前撤销");

        Check(SegmentContains(hdr, "uint32 PumpRetirement()",
                              "bool Clear()", "ReconcileLastReturns();"),
              "MR-C8c 泵动必须先撤销无退休意图的占位，再推进退休簿");

        Check(SegmentContains(cpp, "void MaterialRecipeRegistry::ReconcileLastReturns()",
                              "RetireExecuteStatus MaterialRecipeRegistry::OnExecuteRetirement(",
                              "IsClosing(handle)"),
              "MR-C8d 撤销占位必须先排除已受理退休的身份");

        // 份额作废必须在身份已不可解析之后：权威仍判存活时 Forget 会拒绝。
        Check(OrderedBefore(hdr, "slot_map.TryCloseAndTakeAlive(handed, nullptr, out_blockers);",
                            "ForgetShares(share_handles);"),
              "MR-C9 关闭路径必须等身份失效后再作废份额");

        Check(TailOrdered(hdr, "        bool Clear()",
                          "slot_map.InvalidateAll();", "ForgetShares(share_handles);"),
              "MR-C10 清表路径必须等身份失效后再作废份额");

        // 负向：不得给纹理加份额（会把纹理钉死在显存，破坏异步流送与驱逐）。
        Check(!hdr.Contains("ResourceHolderRegistry<TextureAssetTag>")
           && !cpp.Contains("AcquireTextureShare"),
              "MR-C11 配方不得持纹理份额（纹理按身份引用，可被驱逐后再加载）");

        // 负向：不得声明用途覆盖（配方是 CPU 资产，没有用途集合语义）。
        Check(!hdr.Contains("DeclareFullCoverage("),
              "MR-C12 配方侧不得声明用途覆盖完整");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestMaterialRecipeLifecycle"));

    TestSharesBlockRetirement();
    TestRetirementWithoutShares();
    TestRetirementWithoutRegistry();
    TestClearInvalidatesShares();
    TestRejectsInvalidRequests();
    TestLastReturnWithoutIntent();
    TestSourceContract();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestMaterialRecipeLifecycle: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestMaterialRecipeLifecycle: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
