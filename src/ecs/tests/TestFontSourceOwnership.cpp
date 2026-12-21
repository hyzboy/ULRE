// TestFontSourceOwnership.cpp —— rh4-font-owner / preflight：字体数据源的身份与借用
//
// 背景（inventory 字体行）：进程级 `FontStorage` 以 `Font` 值结构为键缓存
// `FontDataSource*`，`RefAcquire` 被注释掉，整表没有销毁点 —— 既无法判定
// 「同址重建」，也等于进程级永久泄漏。本步给缓存加身份层：键仍是 `Font`，
// 值改为代际句柄；借用期间物理销毁推迟；整个缓存可判定地关闭。
//
// 本测试钉住：
//   F1 身份/借用（行为）：借用期关闭推迟、身份立即失效、归还后载荷交出、
//      槽位复用换代、旧句柄不命中重建对象
//   F2 缓存实现契约：绑定独立 Font 注册域、值存句柄不存指针、三种失败回滚、
//      单条关闭与整域关闭路径、兼容入口经身份层
//   F3 头文件契约：暴露身份/借用/关闭入口，类型别名指向 FontSourceTag
//
// 运行：`TestFontSourceOwnership`，退出码 0 = 全部通过；非零 = 失败阶段号。

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/scene/font/FontSource.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;
    bool g_skipped = false;
    bool g_real_font_ready = false;

    AnsiString g_fail_log;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestFontSourceOwnership 失败（阶段 %d）: %s", g_phase, what);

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

    int CountOccurrences(const AnsiString &src, const char *needle)
    {
        const int   len = static_cast<int>(strlen(needle));
        const char *p   = src.c_str();
        int         n   = 0;

        while (p && (p = strstr(p, needle)) != nullptr)
        {
            ++n;
            p += len;
        }

        return n;
    }

    // ── F1 身份/借用（行为） ────────────────────────────────────────────
    struct FakeSource
    {
        int height = 16;
    };

    using FakeSlotMap = GenerationalSlotMap<FontSourceTag, FakeSource>;
    using FakeBorrow  = ResourceBorrow<FontSourceTag, FakeSource>;

    void TestIdentityBorrowDeferral()
    {
        FakeSlotMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Font)));

        FakeSource latin;
        FakeSource cjk;

        const FontHandle hl = map.Acquire(&latin);
        const FontHandle hc = map.Acquire(&cjk);

        Check(hl.IsValid() && hc.IsValid(), "F1 两个数据源各自拿到有效身份");
        Check(hl != hc, "F1 两个身份互不相同");
        Check(map.PeekForDiagnostics(hl) == &latin, "F1 身份解析到登记对象");
        Check(map.FindHandle(&latin) == hl, "F1 反查给出同一身份");
        Check(map.GetStats().live_count == 2, "F1 存活数为 2");

        {
            FakeBorrow borrow = FakeBorrow::Borrow(map, hl);
            Check(borrow.Get() == &latin, "F1 借用拿到数据源");

            FakeSource *handed = nullptr;
            Check(map.ReleaseSlot(hl, handed) == FakeSlotMap::ReleaseResult::DeferredUses,
                  "F1 有借用在手时物理销毁必须推迟");
            Check(handed == nullptr, "F1 推迟时不得交出载荷");
            Check(!map.IsAlive(hl), "F1 推迟不等于仍可解析：身份立即失效");
            Check(map.PeekForDiagnostics(hl) == nullptr, "F1 失效后新解析必须失败");
            Check(borrow.Get() == &latin, "F1 已借出数据源在归还前仍然安全");
            Check(borrow->height == 16, "F1 借用期载荷内容可读");
        }

        Check(map.IsAlive(hc), "F1 关闭一条不得波及另一条");

        ValueArray<FakeSource *> pending;
        map.TakePendingReleased(pending);
        Check(pending.GetCount() == 1 && pending[0] == &latin,
              "F1 借用归还后推迟载荷被交出（可安全销毁）");

        FakeSource *handed_c = nullptr;
        Check(map.ReleaseSlot(hc, handed_c) == FakeSlotMap::ReleaseResult::Released,
              "F1 无借用时必须立即交出载荷");
        Check(handed_c == &cjk, "F1 交出的必须是登记对象");

        // 同址重建：槽位复用但必须换代，旧句柄不得命中新对象（否则字形缓存串用）。
        const FontHandle rebuilt = map.Acquire(&latin);
        Check(rebuilt.IsValid(), "F1 重建后必须给出有效身份");
        Check(rebuilt != hl && rebuilt != hc, "F1 重建身份不得等于任一旧身份");
        Check(map.PeekForDiagnostics(hl) == nullptr, "F1 旧句柄 hl 不得命中重建对象");
        Check(map.PeekForDiagnostics(hc) == nullptr, "F1 旧句柄 hc 不得命中重建对象");
        Check(map.PeekForDiagnostics(rebuilt) == &latin, "F1 新身份解析到重建对象");

        if (rebuilt.Index() == hl.Index())
            Check(rebuilt.Generation() != hl.Generation(), "F1 复用 hl 槽位必须换代");
        if (rebuilt.Index() == hc.Index())
            Check(rebuilt.Generation() != hc.Generation(), "F1 复用 hc 槽位必须换代");
    }

    // ── F2 缓存实现契约 ─────────────────────────────────────────────────
    void TestCacheSourceContract(const AnsiString &cpp)
    {
        Check(SegmentContains(cpp, "void BindDomainOnce()", "\n            }",
                              "CpuOnly(ResourceKind::Font)"),
              "F2 缓存绑定独立 Font 注册域（跨域/重建失效可判定）");
        Check(strstr(cpp.c_str(), "UnorderedMap<Font,FontHandle>") != nullptr,
              "F2 缓存值存身份而不是裸指针");
        Check(strstr(cpp.c_str(), "UnorderedMap<Font,FontDataSource *>") == nullptr,
              "F2 不得再以裸指针作缓存值");

        Check(SegmentContains(cpp, "if (!source)", "const FontHandle handle",
                              "return FontHandle();"),
              "F2 创建失败不入缓存（不固化瞬时失败）");
        Check(SegmentContains(cpp, "if (!handle.IsValid())", "cache.index.Add(f, handle)",
                              "delete source;"),
              "F2 身份分配失败销毁新建并回滚");
        Check(SegmentContains(cpp, "if (!cache.index.Add(f, handle))", "return existing_source",
                              "ReleaseSlot(handle, handed)"),
              "F2 登记冲突交回槽位");
        Check(SegmentContains(cpp, "if (!cache.index.Add(f, handle))", "return existing_source",
                              "delete handed;"),
              "F2 交回的载荷必须销毁");

        Check(SegmentContains(cpp, "bool ReleaseFontSource(const FontHandle handle)", "\n    }",
                              "DeferredUses"),
              "F2 单条关闭识别借用推迟");
        Check(SegmentContains(cpp, "bool ReleaseFontSource(const FontHandle handle)", "\n    }",
                              "current->RefCount() > 0"),
              "F2 单条关闭拒绝仍被 FontSource 引用的数据源");
        Check(SegmentContains(cpp, "CloseFontSourceCache(", "return result;",
                              "TryCloseAndTakeAlive(handed, nullptr, out_blockers)"),
              "F2 整域关闭走原子「关闭 + 载荷移交」");
        Check(!SegmentContains(cpp, "CloseFontSourceCache(", "return result;",
                               "TakeAllAlive(alive)"),
              "F2 不得再用关闭后取载荷的丢失式组合");
        Check(SegmentContains(cpp, "CloseFontSourceCache(", "return result;",
                              "RefCount() > 0"),
              "F2 整域关闭前普查聚合体引用（不删在用数据源）");
        Check(SegmentContains(cpp, "FontDataSource *AcquireFontDataSource(const Font &f)",
                              "\n    }", "AcquireFontSourceHandle(f)"),
              "F2 兼容入口经身份层（裸指针仅作诊断解析）");
        Check(CountOccurrences(cpp, "slots.Acquire(") == 1,
              "F2 唯一身份发放点");

        // F2（C02 font-shares）：缓存保留份额与消费者份额的接线
        Check(strstr(cpp.c_str(), "ResourceHolderRegistry<FontSourceTag> holders;") != nullptr,
              "F2 缓存必须持有共享权益注册表");
        Check(strstr(cpp.c_str(), "holders.SetLastReturnHook(&OnFontKeeperLastReturn, nullptr);") != nullptr,
              "F2 最后一份 keeper 归还必须受理退休请求");
        Check(SegmentContains(cpp, "bool OnFontKeeperLastReturn(void *, FontHandle handle)",
                              "\n        }",
                              "state.book.Request(handle)"),
              "F2 钩子只受理退休请求，不在其中嵌套泵动");
        Check(SegmentContains(cpp, "bool ReleaseFontSource(const FontHandle handle)", "\n    }",
                              "cache.DropKeeper(handle)"),
              "F2 显式释放/eviction 必须先放弃缓存保留份额");
        Check(SegmentContains(cpp, "bool ReleaseFontSource(const FontHandle handle)", "\n    }",
                              "FontSourceRetirementBlockedByShares(&cache.holders, handle)"),
              "F2 仍有消费者份额时不得物理销毁");
        Check(SegmentContains(cpp, "RetireExecuteStatus ExecuteFontSourceRetirement(",
                              "\n        }",
                              "ReleaseFontSource(handle)"),
              "F2 退休执行器必须由 ReleaseFontSource 一处裁决（不得把缓存保留份额当外部使用者）");
        Check(SegmentContains(cpp, "if (!cache.AddKeeper(handle))", "return FontHandle();",
                              "cache.index.DeleteByKey(f)"),
              "F2 keeper 份额取得失败必须回滚整条缓存登记");
        Check(SegmentContains(cpp, "void ClearKeepers()", "\n            }", "Release()"),
              "F2 域关闭/重建前必须放弃全部 keeper 份额");
    }

    // ── F3 头文件契约 ───────────────────────────────────────────────────
    void TestHeaderContract(const AnsiString &hdr)
    {
        Check(strstr(hdr.c_str(), "using FontSourceSlotMap = GenerationalSlotMap<FontSourceTag,FontDataSource>") != nullptr,
              "F3 身份表用 FontSourceTag 承载 FontDataSource");
        Check(strstr(hdr.c_str(), "using FontSourceBorrow = ResourceBorrow<FontSourceTag,FontDataSource>") != nullptr,
              "F3 借用类型以 FontSourceTag 为标签");
        Check(strstr(hdr.c_str(), "FontHandle AcquireFontSourceHandle(") != nullptr,
              "F3 暴露身份获取入口");
        Check(strstr(hdr.c_str(), "FontSourceBorrow BorrowFontSource(") != nullptr,
              "F3 暴露借用入口");
        Check(strstr(hdr.c_str(), "bool ReleaseFontSource(") != nullptr,
              "F3 暴露单条关闭入口");
        Check(strstr(hdr.c_str(), "CloseFontSourceCache(") != nullptr,
              "F3 暴露整域关闭入口");
        Check(strstr(hdr.c_str(), "DrainFontSourceDestroy();") != nullptr,
              "F3 暴露推迟销毁收割入口");

        Check(strstr(hdr.c_str(), "bool AcquireFontSourceShare(") != nullptr,
              "F3 暴露消费者份额发行入口");
        Check(strstr(hdr.c_str(), "FontSourceRetirementBlockedByShares(") != nullptr,
              "F3 暴露份额准入判据（与借用、完成证据分离）");
        Check(strstr(hdr.c_str(), "ResourceHolderShare<FontSourceTag> default_share;") != nullptr,
              "F3 聚合体必须为默认源持使用份额");
        Check(strstr(hdr.c_str(), "ManagedArray<MappedShare>          mapped_shares;") != nullptr
                  && strstr(hdr.c_str(), "ResourceHolderShare<FontSourceTag>  share;") != nullptr,
              "F3 聚合体必须为映射源分别持使用份额（容量随实际映射源增长）");
    }
    // ── F4 聚合体借用保活（行为，真实字体） ─────────────────────────────
    // 回归：聚合体只持句柄、不持裸指针后，「聚合体活着 ⇒ 数据源不可回收」必须由
    // **槽表借用计数**保证，而不是靠调用方自觉或 RefCount 兜底。
    void TestAggregateHoldsBorrow()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32_t       kSize = 32;

        FontSourceLease source = CreateFontSource(kFont, kSize);

        if (!source)
        {
            if (g_real_font_ready)
            {
                Check(false, "F4 已证明字体可用，聚合体创建失败不得跳过");
                return;
            }
            g_skipped = true;
            GLogWarning(u8"F4 跳过：本机无法创建测试字体（%ls %u）", kFont, kSize);
            return;
        }

        Check(source->GetCharHeight() > 0, "F4 聚合体必须读到缺省源高度（借用成功）");

        FontSourceSlotMap::CloseBlockers blockers;
        Check(FontSourceSlotMap::CloseResult::BlockedByUses == CloseFontSourceCache(&blockers),
              "F4 聚合体存活时关闭缓存必须被借用阻塞");
        Check(blockers.borrow_slots >= 1, "F4 阻塞必须归因到借用槽数");

        // 聚合体销毁 ⇒ 借用归还 ⇒ 关闭成功且载荷被销毁
        source = FontSourceLease();

        Check(FontSourceSlotMap::CloseResult::Closed == CloseFontSourceCache(&blockers),
              "F4 聚合体销毁后关闭必须成功");
        Check(0 == GetFontSourceCount(), "F4 关闭后缓存不得再有存活数据源");
    }
    // ── F5 借用推迟与帧边界收割（rh7-font-retire） ─────────────────────────
    // 缺口：ReleaseFontSource 的 DeferredUses 分支此前没有生产收割者，
    // DrainFontSourceDestroy 只被 CloseFontSourceCache 调用一次。
    // 现在要求：借用期内释放 ⇒ 身份立即失效但载荷保留；借用归还后由
    // DrainFontSourceDestroy 收割；PendingFontSourceDestroyCount 如实反映挂起量。
    void TestDeferredDestroyByBorrow()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32_t       kSize = 36;

        // 先确保缓存是干净的（前面用例可能留下内容）
        CloseFontSourceCache();

        const Font fnt(kFont, 0, kSize);
        const FontHandle handle = AcquireFontSourceHandle(fnt);

        if (!handle.IsValid())
        {
            g_skipped = true;
            GLogWarning(u8"F5 跳过：本机无法创建测试字体（%ls %u）", kFont, kSize);
            return;
        }
        g_real_font_ready = true;

        Check(0 == PendingFontSourceDestroyCount(), "F5 初始推迟表必须为空");

        {
            FontSourceBorrow borrow = BorrowFontSource(handle);
            Check(borrow.IsValid(), "F5 借用必须成功");

            Check(ReleaseFontSource(handle), "F5 借用中释放必须被受理（推迟而非拒绝）");
            Check(!IsFontSourceHandleAlive(handle), "F5 释放后身份必须立即失效");
            // 借用仍在世：载荷由借用租约持有，尚未交回推迟表。
            Check(0 == PendingFontSourceDestroyCount(),
                  "F5 借用未归还时载荷不得提前进入推迟表");

            // 借用未归还时收割不得销毁任何东西
            DrainFontSourceDestroy();
            Check(0 == PendingFontSourceDestroyCount(),
                  "F5 借用未归还时收割不得提前销毁载荷");
        }

        // 借用归还即触发收割（槽表借用钩子）：载荷不应在推迟表里等待下一帧。
        Check(0 == PendingFontSourceDestroyCount(), "F5 借用归还后必须当场收割");
        DrainFontSourceDestroy();
        Check(0 == PendingFontSourceDestroyCount(), "F5 借用归还后收割必须清空推迟表");
        Check(0 == GetFontSourceCount(), "F5 收割后不得再有存活数据源");

        // 幂等：再收割一次不得二次销毁，也不得报错
        DrainFontSourceDestroy();
        Check(0 == PendingFontSourceDestroyCount(), "F5 重复收割必须幂等");
        Check(0 == GetFontSourceCount(), "F5 重复收割不得改变存活数");
    }
    // ── F6 使用权益与全局退休的区分（行为，真实字体） ───────────────────
    // 缓存保留份额表达「缓存还留着它」；消费者份额表达「聚合体还在用」。
    // 前者不阻止**显式**全局退休；后者使退休保持 Waiting，直到最后一份归还。
    void TestHolderSharesGateRetirement()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32_t       kSize = 40;

        CloseFontSourceCache();

        // ① 仅缓存保留份额：显式退休必须优先，不必等 eviction。
        FontHandle first = AcquireFontSourceHandle(Font(kFont, 0, kSize));

        if (!first.IsValid())
        {
            if (g_real_font_ready)
            {
                Check(false, "F6 已证明字体可用，身份获取失败不得跳过");
                return;
            }
            g_skipped = true;
            GLogWarning(u8"F6 跳过：本机无法创建测试字体（%ls %u）", kFont, kSize);
            return;
        }
        g_real_font_ready = true;

        Check(RequestReleaseFontSource(first) == RetireAcceptStatus::Accepted,
              "F6 显式全局退休必须被受理");
        PumpFontSourceRetirement();
        Check(!IsFontSourceHandleAlive(first),
              "F6 仅缓存保留份额不得阻止显式全局退休");
        Check(0u == PendingFontSourceRetirementCount(),
              "F6 无消费者份额时必须当场收敛");

        // ② 消费者份额在世：退休保持 Waiting，最后一份归还后才收敛。
        FontHandle second = AcquireFontSourceHandle(Font(kFont, 0, kSize + 4));
        Check(second.IsValid(), "F6 第二轮身份必须获取成功");

        ResourceHolderShare<FontSourceTag> consumer;
        Check(AcquireFontSourceShare(second, consumer),
              "F6 消费者份额必须发行成功");

        Check(RequestReleaseFontSource(second) == RetireAcceptStatus::Accepted,
              "F6 有消费者在用时显式退休仍应受理（转入 Waiting）");
        PumpFontSourceRetirement();
        Check(IsFontSourceHandleAlive(second),
              "F6 消费者份额未归还不能让身份失效");
        Check(1u == PendingFontSourceRetirementCount(),
              "F6 消费者份额必须让退休请求保持挂起");

        Check(consumer.Release() == HolderReleaseStatus::ReleasedLast,
              "F6 最后一份消费者份额归还必须报告 ReleasedLast");
        PumpFontSourceRetirement();
        Check(!IsFontSourceHandleAlive(second),
              "F6 最后一份份额归还后退休必须收敛");
        Check(0u == PendingFontSourceRetirementCount(),
              "F6 收敛后不得残留退休请求");

        // ③ 关闭重建：关闭后仍能重新建域并再次关闭。
        FontSourceSlotMap::CloseBlockers blockers;
        Check(CloseFontSourceCache(&blockers) == FontSourceSlotMap::CloseResult::Closed,
              "F6 缓存必须可关闭到终态");
        Check(0u == GetFontSourceCount(), "F6 关闭后不得残留数据源");

        FontHandle rebuilt = AcquireFontSourceHandle(Font(kFont, 0, kSize + 8));
        Check(rebuilt.IsValid(), "F6 关闭后必须能重建字体缓存");
        Check(CloseFontSourceCache(&blockers) == FontSourceSlotMap::CloseResult::Closed,
              "F6 重建后的缓存必须能再次关闭");
    }

    // ── F7 映射份额空洞去重（行为，真实字体） ───────────────────────────
    //
    // `AcquireMappedShare` 必须先在整张表里查重，再找空位。否则前面的源被移除
    // 形成空洞后，再给「已经映射在后面的源」登记，会在空洞里重复发一份份额；
    // 而 `ReleaseMappedShare` 只归还第一份 —— 残留的份额让源永远无法退休。
    void TestMappedShareHoleDedup()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");

        CloseFontSourceCache();

        FontSourceLease base = CreateFontSource(kFont, 40);

        if (!base)
        {
            if (g_real_font_ready)
            {
                Check(false, "F7 已证明字体可用，聚合体创建失败不得跳过");
                return;
            }
            g_skipped = true;
            return;
        }
        g_real_font_ready = true;

        const FontHandle b = AcquireFontSourceHandle(Font(kFont, 0, 44));
        const FontHandle c = AcquireFontSourceHandle(Font(kFont, 0, 48));

        Check(b.IsValid() && c.IsValid(), "F7 两个映射源身份必须获取成功");

        if (!b.IsValid() || !c.IsValid())
            return;

        const UnicodeBlock blk0 = static_cast<UnicodeBlock>(0);
        const UnicodeBlock blk1 = static_cast<UnicodeBlock>(1);
        const UnicodeBlock blk2 = static_cast<UnicodeBlock>(2);

        base->Add(blk0, b);        // 槽位 0 = b
        base->Add(blk1, c);        // 槽位 1 = c
        base->Remove(blk0);        // 槽位 0 变空洞
        base->Add(blk2, c);        // 缺陷：在空洞里重复发行 c 的份额
        base->Remove(c);           // 只归还第一份，另一份残留

        // 聚合体仍在世但已不再映射 c：c 只剩缓存 keeper 份额。
        Check(RequestReleaseFontSource(c) == RetireAcceptStatus::Accepted,
              "F7 c 的退休请求必须被受理");
        PumpFontSourceRetirement();

        Check(!IsFontSourceHandleAlive(c),
              "F7 映射份额不得因空洞重复发行；移除映射后 c 必须可以退休");
    }

    // ── F8 最后消费者归还必须自动推进（行为，真实字体） ─────────────────
    //
    // 生产路径不得依赖调用方手动 `PumpFontSourceRetirement`：最后一份消费者
    // 份额归还时，责任必须被自动交接到退休执行器并当场收敛。
    void TestLastConsumerAutoConvergence()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32_t       kSize = 52;

        CloseFontSourceCache();

        FontSourceLease base = CreateFontSource(kFont, kSize);

        if (!base)
        {
            if (g_real_font_ready)
            {
                Check(false, "F8 已证明字体可用，聚合体创建失败不得跳过");
                return;
            }
            g_skipped = true;
            return;
        }
        g_real_font_ready = true;

        const FontHandle h = FindFontSourceHandle(Font(kFont, 0, kSize));

        Check(h.IsValid(), "F8 聚合体默认源身份必须可查");
        Check(RequestReleaseFontSource(h) == RetireAcceptStatus::Accepted,
              "F8 有消费者在用时退休仍应受理");
        Check(IsFontSourceHandleAlive(h),
              "F8 消费者份额仍在世时身份必须保持");
        Check(PendingFontSourceRetirementCount() == 1u,
              "F8 受理后应有一条待退休请求");

        base = FontSourceLease();   // 销毁聚合体：归还借用与最后一份消费者份额

        // 不调用 PumpFontSourceRetirement —— 生产路径必须自动收敛。
        Check(!IsFontSourceHandleAlive(h),
              "F8 最后消费者归还必须自动推进退休，不得依赖手动泵");
        Check(PendingFontSourceRetirementCount() == 0u,
              "F8 自动收敛后不得残留待退休请求");
    }

    // ── F10 映射源容量不得是静默的固定上限（行为，真实字体） ─────────────
    void TestMappedShareCapacity()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr int            kFill  = 16;

        CloseFontSourceCache();

        FontSourceLease base = CreateFontSource(kFont, 20);

        if (!base)
        {
            if (g_real_font_ready)
            {
                Check(false, "F10 已证明字体可用，聚合体创建失败不得跳过");
                return;
            }
            g_skipped = true;
            return;
        }
        g_real_font_ready = true;

        FontHandle filled[kFill];
        bool all_valid = true;

        for (int i = 0; i < kFill; ++i)
        {
            filled[i] = AcquireFontSourceHandle(Font(kFont, 0, 40 + i));
            if (!filled[i].IsValid())
                all_valid = false;
        }

        if (!all_valid)
        {
            g_skipped = true;
            GLogWarning(u8"F10 跳过：本机无法建立 %d 个映射源", kFill);
            return;
        }

        Check(all_valid, "F10 前 16 个映射源身份必须全部获取成功");

        for (int i = 0; i < kFill; ++i)
            base->Add(static_cast<UnicodeBlock>(i), filled[i]);

        const FontHandle extra = AcquireFontSourceHandle(Font(kFont, 0, 60));

        Check(extra.IsValid(), "F10 第 17 个映射源身份必须获取成功");

        if (!extra.IsValid())
            return;

        base->Add(static_cast<UnicodeBlock>(kFill), extra);

        // 若聚合体真的持有该映射，其消费者份额必须让退休保持等待。
        Check(RequestReleaseFontSource(extra) == RetireAcceptStatus::Accepted,
              "F10 第 17 个映射源的退休请求必须被受理");
        Check(IsFontSourceHandleAlive(extra),
              "F10 第 17 个映射必须真的登记成功；固定 16 项上限不得静默丢弃");
    }

    // ── F11 份额发行必须经过本缓存权威（行为） ───────────────────────────
    void TestForeignDomainShareRejected()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");

        CloseFontSourceCache();

        FontSourceLease base = CreateFontSource(kFont, 24);

        if (!base)
        {
            if (g_real_font_ready)
            {
                Check(false, "F11 已证明字体可用，聚合体创建失败不得跳过");
                return;
            }
            g_skipped = true;
            return;
        }
        g_real_font_ready = true;

        FontHandle::SlotRef slot;
        slot.index      = 3;
        slot.generation = 1;

        // 结构有效，但不属于本缓存的字体域。
        const FontHandle foreign = FontHandle::Make(0xFA11ull, slot);

        ResourceHolderShare<FontSourceTag> share;
        const bool acquired = AcquireFontSourceShare(foreign, share);

        if (acquired)
            share.Release();

        Check(!acquired,
              "F11 非本缓存权威的域句柄不得发行份额：结构有效不等于可发行");
    }

    // ── F9 关闭必须把消费者份额当作阻塞条件（行为，真实字体） ───────────
    //
    // 两个真实聚合体（以及未激活的映射源）持有消费者份额时，关闭必须报告
    // 阻塞，且**不得**进入破坏性失效阶段 —— 身份必须仍然有效。
    void TestCloseBlockedByConsumerShares()
    {
        using namespace hgl::scene;

        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32_t       kSize = 56;

        CloseFontSourceCache();

        FontSourceLease a1 = CreateFontSource(kFont, kSize);
        FontSourceLease a2 = CreateFontSource(kFont, kSize);
        FontSourceLease mapped = CreateFontSource(kFont, kSize + 4);

        if (!a1 || !a2 || !mapped)
        {
            if (g_real_font_ready)
            {
                Check(false, "F9 已证明字体可用，聚合体创建失败不得跳过");
                return;
            }
            g_skipped = true;
            return;
        }
        g_real_font_ready = true;

        const FontHandle shared = FindFontSourceHandle(Font(kFont, 0, kSize));

        Check(shared.IsValid(), "F9 两个聚合体必须解析到同一缓存身份");

        // 未激活的映射源：只持消费者份额，没有任何借用。
        const FontHandle cjk = AcquireFontSourceHandle(Font(kFont, 0, kSize + 8));

        Check(cjk.IsValid(), "F9 映射源身份必须获取成功");

        if (cjk.IsValid())
            mapped->Add(static_cast<UnicodeBlock>(0), cjk);

        FontSourceSlotMap::CloseBlockers blockers;
        const FontSourceSlotMap::CloseResult result = CloseFontSourceCache(&blockers);

        Check(result != FontSourceSlotMap::CloseResult::Closed,
              "F9 仍有消费者份额时缓存关闭不得报告成功");
        Check(IsFontSourceHandleAlive(shared),
              "F9 关闭被阻塞时不得提前失效仍在被使用的身份");
        Check(!cjk.IsValid() || IsFontSourceHandleAlive(cjk),
              "F9 未激活映射源的身份不得在关闭被拒时失效");
    }

}//namespace

int main(int, char **)
{
    hgl::logger::InitLogger(OS_TEXT("TestFontSourceOwnership"));
    AnsiString cpp;
    AnsiString hdr;

    if (!ReadSource(OS_TEXT("src/Scene/font/FontDataSourceManage.cpp"), cpp)
        || !ReadSource(OS_TEXT("inc/hgl/scene/font/FontSource.h"), hdr))
    {
        GLogError(u8"TestFontSourceOwnership: 读取字体缓存源文件失败");
        return 9;
    }

    g_phase = 1; TestIdentityBorrowDeferral();
    g_phase = 2; TestCacheSourceContract(cpp);
    g_phase = 3; TestHeaderContract(hdr);
    g_phase = 5; TestDeferredDestroyByBorrow();
    g_phase = 4; TestAggregateHoldsBorrow();
    g_phase = 6; TestHolderSharesGateRetirement();
    g_phase = 7; TestMappedShareHoleDedup();
    g_phase = 8; TestLastConsumerAutoConvergence();
    g_phase = 10; TestMappedShareCapacity();
    g_phase = 11; TestForeignDomainShareRejected();
    g_phase = 9; TestCloseBlockedByConsumerShares();

    if (g_failed == 0)
    {
        if (g_skipped)
        {
            GLogWarning(u8"TestFontSourceOwnership 未完整执行：字体不可用");
            return 77;
        }
        GLogInfo(u8"TestFontSourceOwnership 全部通过：%d 项断言", g_passed);
        return 0;
    }

    GLogError(u8"TestFontSourceOwnership 失败 %d 项（通过 %d 项），最后阶段 %d",
              g_failed, g_passed, g_phase);

    {
        AutoDelete<hgl::io::FileOutputStream> fos(
            hgl::io::CreateFileOutputStream(OS_TEXT("TestFontSourceOwnership.failures.txt")));

        if (fos)
            fos->Write(g_fail_log.c_str(), static_cast<int64>(g_fail_log.Length()));
    }

    return g_phase;
}
