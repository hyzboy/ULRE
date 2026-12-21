/**
 * TestTextureAssetShares —— c24c-texture-shares：纹理资产的「消费者份额」。
 *
 * ── 为什么要份额（接 c24b 的审计结论）─────────────────────────────────────────
 *
 * 纹理退休前必须能回答「还有谁在用这张图」。此前有三条答案：借用计数（描述符写入
 * 窗口）、材质行可达性（c24d）、以及**纯靠谁创建谁持有**。第三条对天空/IBL 这类
 * 「bindless 句柄直接进 env profile」的消费者完全不可查 —— 它既不进材质行，也不进
 * 任何用途集合。份额补的就是这一条：最后一份归还之前，退休必须等待。
 *
 * 本测试钉两件事：
 *   TAS-1..4   份额注册表在 `TextureAssetTag` 这一实例上的**真行为**（最后一份归还
 *              的同步交接、交接被拒时责任保留、身份作废后槽位不泄漏）；
 *   TAS-C1..C6 **源码契约**：退休门确实读份额、最后归还确实挂到凭据退休簿、关闭与
 *              泵动确实清理份额台账。
 *
 * 为什么份额不能替代用途证据（写在这里防止后来者混用）：份额是「消费者声明我要长期
 * 持有」，用途是「某个命令单元此刻在飞」；二者回答不同问题，退休门取并集。
 */

#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>

#include <cstring>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;

    using Registry = ResourceHolderRegistry<TextureAssetTag>;
    using Handle   = ResourceHandle<TextureAssetTag>;
    using Share    = ResourceHolderShare<TextureAssetTag>;

    int g_failed = 0;
    int g_checks = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[TAS] 失败: %s", what);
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

    Handle MakeHandle(const uint32 index, const uint32 generation)
    {
        return Handle::Make(7, Handle::SlotRef{index, generation});
    }

    // ── 最后归还钩子的观测桩 ────────────────────────────────────────────────
    struct HookProbe
    {
        int      calls       = 0;
        Handle   last_handle;
        bool     accept      = true;
    };

    bool HookThunk(void *user, Handle handle)
    {
        HookProbe *const probe = static_cast<HookProbe *>(user);

        if (!probe)
            return false;

        ++probe->calls;
        probe->last_handle = handle;
        return probe->accept;
    }

    // ── TAS-1/2：钩子只在最后一份归还时触发，且带上正确的句柄 ────────────────
    void TestLastReturnHook()
    {
        Registry registry;
        HookProbe probe;

        registry.SetLastReturnHook(&HookThunk, &probe);

        const Handle handle = MakeHandle(11, 1);

        Share a, b;

        if (!Check(registry.Acquire(handle, a) == HolderAcquireStatus::Ok,
                   "TAS-1 第一份份额必须发行成功"))
            return;

        if (!Check(registry.Acquire(handle, b) == HolderAcquireStatus::Ok,
                   "TAS-1 第二份份额必须发行成功"))
            return;

        Check(registry.HasAny(handle), "TAS-1 有份额时 HasAny 必须为真");

        Check(a.Release() == HolderReleaseStatus::Released,
              "TAS-2 归还非最后一份不得报 ReleasedLast");
        Check(probe.calls == 0,
              "TAS-2 仍有其他份额时不得触发最后归还钩子");
        Check(registry.HasAny(handle), "TAS-2 归还一份后仍须报有份额");

        Check(b.Release() == HolderReleaseStatus::ReleasedLast,
              "TAS-1 归还最后一份必须报 ReleasedLast");
        Check(probe.calls == 1, "TAS-1 最后一份归还必须恰好触发一次钩子");
        Check(probe.last_handle == handle,
              "TAS-1 钩子必须带回收归的那个句柄");
        Check(!registry.HasAny(handle), "TAS-1 全部归还后不得再报有份额");
        Check(registry.GetStats().last_return_handoff_ok == 1,
              "TAS-1 交接被受理必须计入 handoff_ok（待交接记录由管理器泵动收割，不在此处清零）");
    }

    // ── TAS-3：交接被拒 ⇒ 责任留在注册表（不得当成已完成）──────────────────
    void TestHandoffRejectedKeepsResponsibility()
    {
        Registry registry;
        HookProbe probe;
        probe.accept = false;

        registry.SetLastReturnHook(&HookThunk, &probe);

        const Handle handle = MakeHandle(12, 1);

        Share a;
        if (!Check(registry.Acquire(handle, a) == HolderAcquireStatus::Ok,
                   "TAS-3 前置：份额必须发行成功"))
            return;

        // 交接被拒 ⇒ 归还必须报 `HandoffDeferred`，让调用方看见「准入没关」，
        // 而不是收到一个看起来成功的 `ReleasedLast`。
        Check(a.Release() == HolderReleaseStatus::HandoffDeferred,
              "TAS-3 交接被拒时归还必须报 HandoffDeferred（不得伪装成已受理）");
        Check(probe.calls == 1, "TAS-3 钩子必须被调用一次");
        Check(registry.HasPendingReturn(handle),
              "TAS-3 交接被拒时必须保留待交接责任（不得当成已完成）");
        Check(registry.GetStats().last_return_handoff_failed >= 1,
              "TAS-3 交接被拒必须计入 handoff_failed");
        Check(registry.GetStats().pending_returns >= 1,
              "TAS-3 被拒的交接必须留在待交接计数里");
    }

    // ── TAS-4：最后一份归还后准入已按退休意图关闭，不得再发行新份额 ──────────
    //
    // 这条是份额机制的**核心保护**：最后一份归还与「不再接受新依赖」必须是同一个
    // 边界，否则退休判定刚通过，又有消费者拿到份额并继续采样。
    void TestNoAcquireAfterLastReturn()
    {
        Registry registry;              // 不装钩子：责任由注册表的 pending_return 承接

        const Handle handle = MakeHandle(13, 1);

        Share a;
        if (!Check(registry.Acquire(handle, a) == HolderAcquireStatus::Ok,
                   "TAS-4 前置：份额必须发行成功"))
            return;

        Check(a.Release() == HolderReleaseStatus::ReleasedLast,
              "TAS-4 最后一份归还必须报 ReleasedLast");
        Check(registry.HasPendingReturn(handle),
              "TAS-4 最后归还必须留下待交接记录（= 退休意图）");

        Share b;
        Check(registry.Acquire(handle, b) != HolderAcquireStatus::Ok,
              "TAS-4 已进入待交接的身份不得再发行新份额（否则退休窗口被重新打开）");
        Check(!b.IsValid(), "TAS-4 被拒的发行不得交付一份有效份额");
    }

    // ── TAS-C：源码契约 ────────────────────────────────────────────────────
    void TestSourceContract()
    {
        AnsiString table_cpp, table_hdr, manager_cpp, manager_hdr, ctx_cpp, ctx_hdr;

        if (!Check(ReadSource(OS_TEXT("src/Scene/module/TextureAssetTable.cpp"), table_cpp)
                && ReadSource(OS_TEXT("inc/hgl/scene/module/TextureAssetTable.h"), table_hdr)
                && ReadSource(OS_TEXT("src/Scene/module/TextureManager.cpp"), manager_cpp)
                && ReadSource(OS_TEXT("inc/hgl/scene/module/TextureManager.h"), manager_hdr)
                && ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_cpp)
                && ReadSource(OS_TEXT("inc/hgl/scene/vulkan/GraphicsContext.h"), ctx_hdr),
                   "TAS-C0 必须能读到纹理管理侧与上下文源码（cwd = 仓库根）"))
            return;

        // ① 退休门确实读份额，且排在借用门之后（先借后份额，两套证据都要）。
        Check(SegmentContains(table_cpp, "bool TextureAssetTable::RetireAdmission(",
                              "\n    bool TextureAssetTable::RetireTextureAsset(", "holders->HasAny(handle)"),
              "TAS-C1 退休准入必须读份额（有份额就拒绝退休）");

        // c24e：静默退休不得自成一套判据（旧实现缺份额门，关闭期会越过消费者）。
        Check(SegmentContains(table_cpp, "bool TextureAssetTable::RetireTextureAsset(",
                              "bool TextureAssetTable::RetireTextureAssetOnQuiesce", "RetireAdmission(handle)")
           && SegmentContains(table_cpp, "bool TextureAssetTable::RetireTextureAssetOnQuiesce(",
                              "\n    }", "RetireAdmission(handle)"),
              "TAS-C11 普通与静默退休必须共用同一份消费者证据判据（c24e）");

        Check(OrderedBefore(table_cpp, "slot_map.BorrowCountOf(handle) > 0",
                            "holders->HasAny(handle)"),
              "TAS-C2 份额门必须排在借用门之后（两套证据都要过）");

        // ② 最后一份归还必须挂到凭据退休簿，而不是只把责任留在注册表。
        Check(manager_hdr.Contains("void SetTextureHolders(")
           && manager_hdr.Contains("ResourceHolderRegistry<TextureAssetTag> *texture_holders"),
              "TAS-C3 纹理管理器必须持有份额注册表的非拥有指针");

        Check(SegmentContains(manager_cpp, "void TextureManager::SetTextureHolders(",
                              "\n}", "SetLastReturnHook("),
              "TAS-C4 注入份额注册表时必须安装最后归还钩子");

        Check(SegmentContains(manager_cpp, "bool TextureManager::TextureLastShareReturnThunk(",
                              "\n}", "ParkTextureAsset(handle)"),
              "TAS-C5 最后归还钩子必须把句柄泊入凭据退休请求簿");

        // ③ 上下文把值成员的注册表交给模块（非拥有）。
        Check(ctx_hdr.Contains("ResourceHolderRegistry<TextureAssetTag> texture_holders_"),
              "TAS-C6 份额注册表必须是上下文的**值成员**（寿命长于纹理模块）");
        Check(ctx_cpp.Contains("tex_manager->SetTextureHolders(&texture_holders_)"),
              "TAS-C6 上下文必须在初始化时把份额注册表交给纹理管理器");

        // ④ 关闭与泵动都要清理份额台账，否则长期运行会耗尽容量。
        Check(table_cpp.Contains("holders->Forget("),
              "TAS-C7 身份失效（退休 / 整表关闭）必须 Forget 份额记录");
        Check(manager_cpp.Contains("texture_holders->DrainOrphans()")
           && manager_cpp.Contains("texture_holders->ReapStalePendingReturns()"),
              "TAS-C8 每帧泵动必须收割异线程责任并清掉身份已死的待交接记录");

        // ⑤ 负向：份额不是覆盖证据。声明「用途覆盖完整」仍然禁止（c24a/c24d 纪律）。
        Check(!manager_cpp.Contains("DeclareFullCoverage("),
              "TAS-C9 纹理侧不得因有份额就声明用途覆盖完整");

        // ⑥ 最后归还留下的占位不得把「仍可解析」的身份永久锁死（fix-last-return-intent）。
        // 纹理的退休意图是「没人用了」，因此钩子保留；但发行侧必须先撤销无退休
        // 意图的占位 —— 退休尝试仍会被 `HasAny` 挡住，撤销不会导致提前销毁。
        Check(SegmentContains(table_hdr, "bool AcquireShare(",
                              "ResourceHolderRegistry<TextureAssetTag> *holders = nullptr",
                              "WithdrawPendingReturn(handle)"),
              "TAS-C10 纹理发行必须先撤销无退休意图的待交接占位（否则身份永久取不到份额）");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestTextureAssetShares"));

    TestLastReturnHook();
    TestHandoffRejectedKeepsResponsibility();
    TestNoAcquireAfterLastReturn();
    TestSourceContract();

    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestTextureAssetShares: %d 项全部通过 ===", g_checks);
        return 0;
    }

    GLogError(u8"=== TestTextureAssetShares: %d 项检查，%d 项失败 ===", g_checks, g_failed);
    return 1;
}
