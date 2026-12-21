// TestFontSourceRegistry.cpp —— b4a：字体聚合体注册表的身份、借用与释放语义
//
// 背景（清单 FT-1）：字体聚合体 `FontSource` 此前由 `FontSourceLease` 的裸指针
// 包装保活、`delete` 直接销毁，而 `TextComponent` 存的是裸 `FontSource*`。于是
// 「谁拥有这个聚合体」有两个答案，且「我手里的指针还指向同一个聚合体吗」无法回答。
//
// 本测试钉住注册表（唯一所有者）的五类语义（全部无需 GPU）：
//   FR-1 同键复用：同一 (名称, 尺寸) 两次请求返回**同一代际身份**
//   FR-2 异键隔离：不同尺寸 / 不同名称 / 有无 CJK 各自独立
//   FR-3 借用保护：借用期内 `RequestRelease` 受理但载荷不回收；归还后泵回收
//   FR-4 无借用即回收：`RequestRelease` 当场让身份失效
//   FR-5 关闭仲裁：借用未归还 ⇒ `Clear` 拒绝并计数；归还后 `Clear` 成功
//   FR-6 直连源：`AdoptFontSource` 接管点阵数据源所有权，释放时随聚合体销毁
//
// 运行：`TestFontSourceRegistry`，退出码 0 = 全部通过。

#include <hgl/scene/font/FontSource.h>
#include <hgl/scene/font/FontSourceRegistry.h>
#include <hgl/scene/font/MonoBitmapFontSource.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include "LifecycleTestAccess.h"
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;
    int g_passed = 0;
    int g_phase  = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestFontSourceRegistry 失败（阶段 %d）: %s", g_phase, what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 取一个在测试环境里可用的字体名（与 TestMonoBitmapFontSource 用同一点阵文件，
    /// 但聚合体只要求数据源能建立，不要求字形齐备）。
    const os_char *ProbeFontName()
    {
        return OS_TEXT("res/font/VGA8.F16");
    }

    class CountingDataSource final : public FontDataSource
    {
        int *alive;
        int *destroyed;

    public:
        CountingDataSource(int *a, int *d) : alive(a), destroyed(d) { ++*alive; }
        ~CountingDataSource() override { --*alive; ++*destroyed; }

        FontBitmap *GetCharBitmap(const u32char &) override { return nullptr; }
        const bool GetCharMetrics(CharMetricsInfo &, const u32char &) override { return false; }
        int GetCharHeight() const override { return 11; }
    };

    void TestAdoptionFailureOwnership()
    {
        g_phase = 7;

        FontSourceRegistry registry;
        int alive = 0;
        int destroyed = 0;

        CountingDataSource *first = new CountingDataSource(&alive, &destroyed);
        const FontAggregateHandle live = registry.AdoptDirectSource(first, "ReviewOwnershipLive");

        if (!Check(live.IsValid(), "接管成功必须返回有效聚合体"))
            return;

        Check(alive == 1 && destroyed == 0, "接管成功后调用方不得销毁数据源");
        Check(registry.Borrow(live)->GetCharHeight() == 11, "接管成功后数据源必须可访问");

        CountingDataSource *duplicate = new CountingDataSource(&alive, &destroyed);
        Check(!registry.AdoptDirectSource(duplicate, "ReviewOwnershipLive").IsValid(),
              "重复标签必须在接管前被拒绝");
        Check(alive == 2 && destroyed == 0, "重复标签失败后数据源仍归调用方所有");
        DestroyUnadoptedDataSource(duplicate);
        Check(alive == 1 && destroyed == 1, "重复标签失败后调用方必须且只能销毁一次");
        Check(registry.Borrow(live)->GetCharHeight() == 11, "重复接管失败不得影响已有聚合体");

        Check(registry.RequestRelease(live), "成功接管的聚合体必须可释放");
        Check(alive == 0 && destroyed == 2, "释放聚合体必须精确销毁其数据源一次");
        Check(registry.LiveCount() == 0 && registry.GetEntryCount() == 0,
              "成功路径释放后不得残留槽位或键记录");

        g_phase = 8;

        FontSourceRegistry fault_registry;
        CountingDataSource *slot_fail = new CountingDataSource(&alive, &destroyed);
        FontSourceRegistryTestAccess::SetSlotFaultInjection(fault_registry, true, false);
        const FontAggregateHandle failed_slot = fault_registry.AdoptDirectSource(slot_fail, "ReviewOwnershipSlot");
        FontSourceRegistryTestAccess::SetSlotFaultInjection(fault_registry, false, false);

        Check(!failed_slot.IsValid(), "槽位取得失败时接管必须失败");
        Check(alive == 1 && destroyed == 2, "槽位失败后数据源仍归调用方所有");
        DestroyUnadoptedDataSource(slot_fail);
        Check(alive == 0 && destroyed == 3, "槽位失败后调用方必须且只能销毁一次");
        Check(fault_registry.LiveCount() == 0 && fault_registry.GetEntryCount() == 0,
              "槽位失败不得留下存活聚合体或键记录");

        FontSourceRegistryTestAccess::SetSlotFaultInjection(fault_registry, true, false);
        const FontAggregateHandle failed_request = fault_registry.RequestFontSource(ProbeFontName(), 31);
        FontSourceRegistryTestAccess::SetSlotFaultInjection(fault_registry, false, false);
        Check(!failed_request.IsValid(), "常规请求也必须传播槽位取得失败");
        Check(fault_registry.LiveCount() == 0 && fault_registry.GetEntryCount() == 0,
              "常规请求失败后不得残留聚合体");

        const FontAggregateHandle recovered_request = fault_registry.RequestFontSource(ProbeFontName(), 31);
        Check(recovered_request.IsValid(), "故障关闭后请求字体必须恢复");
        fault_registry.RequestRelease(recovered_request);

        g_phase = 9;

        for (int pass = 0; pass < 2; ++pass)
        {
            FontSourceRegistry entry_registry;
            const bool fail_free = (pass != 0);
            const char *tag = fail_free ? "ReviewOwnershipEntryFree" : "ReviewOwnershipEntry";
            const int destroyed_before = destroyed;
            CountingDataSource *entry_fail = new CountingDataSource(&alive, &destroyed);

            FontSourceRegistryTestAccess::FailNextEntryRegistration(entry_registry);
            FontSourceRegistryTestAccess::SetSlotFaultInjection(entry_registry, false, fail_free);

            const FontAggregateHandle failed_entry = entry_registry.AdoptDirectSource(entry_fail, tag);

            FontSourceRegistryTestAccess::SetSlotFaultInjection(entry_registry, false, false);

            Check(!failed_entry.IsValid(), "键登记失败时接管必须失败");
            Check(alive == 1 && destroyed == destroyed_before, "键登记失败后数据源仍归调用方所有");
            Check(entry_registry.LiveCount() == 0 && entry_registry.GetEntryCount() == 0,
                  "键登记失败必须撤销槽位，不得留下半条目");

            DestroyUnadoptedDataSource(entry_fail);
            Check(alive == 0 && destroyed == destroyed_before + 1,
                  "键登记失败后调用方必须且只能销毁一次");

            CountingDataSource *retry = new CountingDataSource(&alive, &destroyed);
            const FontAggregateHandle recovered = entry_registry.AdoptDirectSource(retry, tag);

            Check(recovered.IsValid(), "登记回滚后同标签必须可以重新接管");
            Check(entry_registry.RequestRelease(recovered), "恢复后的聚合体必须可释放");
            Check(alive == 0 && destroyed == destroyed_before + 2 && entry_registry.LiveCount() == 0,
                  "恢复路径释放后必须精确销毁数据源一次");
        }
    }

    // ── FR-1 / FR-2：身份稳定与键隔离 ──────────────────────────────────────
    void TestIdentityAndKeyIsolation()
    {
        g_phase = 1;

        FontSourceRegistry registry;

        const FontAggregateHandle a = registry.RequestFontSource(ProbeFontName(), 16);
        const FontAggregateHandle a2 = registry.RequestFontSource(ProbeFontName(), 16);

        if (!Check(a.IsValid(), "FR-1 首次请求必须拿到有效身份"))
            return;

        Check(a2 == a, "FR-1 同键重复请求必须返回同一代际身份");
        Check(registry.LiveCount() == 1, "FR-1 同键复用不得产生第二个聚合体");
        Check(registry.GetEntryCount() == 1, "FR-1 键记录必须唯一");

        g_phase = 2;

        const FontAggregateHandle b = registry.RequestFontSource(ProbeFontName(), 24);

        Check(b.IsValid() && !(b == a), "FR-2 不同尺寸必须得到不同身份");
        Check(registry.LiveCount() == 2, "FR-2 异键必须产生独立聚合体");

        // 无借用 ⇒ 立即回收
        Check(registry.RequestRelease(a), "FR-4 无借用时释放必须受理");
        Check(!registry.IsAlive(a), "FR-4 受理后身份必须立即失效");
        Check(registry.LiveCount() == 1, "FR-4 载荷必须当场回收");
        Check(!registry.RequestRelease(a), "FR-4 重复释放必须被拒绝");

        // 回收后同键再请求：新代际（不复活旧身份）
        const FontAggregateHandle a3 = registry.RequestFontSource(ProbeFontName(), 16);

        Check(a3.IsValid() && !(a3 == a), "FR-4 回收后同键必须拿到新代际身份");

        registry.RequestRelease(b);
        registry.RequestRelease(a3);
    }

    // ── FR-3：借用保护 ─────────────────────────────────────────────────────
    void TestBorrowProtectsPayload()
    {
        g_phase = 3;

        FontSourceRegistry registry;

        const FontAggregateHandle h = registry.RequestFontSource(ProbeFontName(), 16);
        if (!Check(h.IsValid(), "FR-3 请求必须成功"))
            return;

        {
            FontAggregateBorrow borrow = registry.Borrow(h);

            Check(borrow ? true : false, "FR-3 借用必须成功");

            // 借用期内受理释放：身份必须仍有效（载荷不能提前回收）
            Check(registry.RequestRelease(h), "FR-3 借用期内释放必须受理");
            Check(registry.IsAlive(h), "FR-3 受理后身份在借用归还前必须仍然有效");
            Check(registry.LiveCount() == 1, "FR-3 载荷不得提前回收");
            Check(registry.PendingCount() == 1, "FR-3 必须登记为待推进请求");

            // 借用未归还时泵不得回收
            Check(registry.PumpRetirement() == 0, "FR-3 借用未归零时泵不得回收");
        }

        // 借用已归还：泵推进
        const uint32 released = registry.PumpRetirement();

        Check(released >= 1u, "FR-3 借用归还后泵必须回收载荷");
        Check(!registry.IsAlive(h), "FR-3 回收后身份必须失效");
        Check(registry.LiveCount() == 0, "FR-3 回收后不得有存活聚合体");
        Check(registry.PendingCount() == 0, "FR-3 回收后不得残留请求");
    }

    // ── FR-5：关闭仲裁 ─────────────────────────────────────────────────────
    void TestCloseArbitration()
    {
        g_phase = 4;

        FontSourceRegistry registry;

        const FontAggregateHandle h = registry.RequestFontSource(ProbeFontName(), 16);
        if (!Check(h.IsValid(), "FR-5 请求必须成功"))
            return;

        FontAggregateBorrow borrow = registry.Borrow(h);

        Check(!FontSourceRegistryTestAccess::Clear(registry),
              "FR-5 借用未归还时整表关闭必须被拒绝");
        Check(registry.GetRetainedOnCloseCount() >= 1u, "FR-5 拒绝必须计数（可见的残留）");
        Check(registry.IsAlive(h), "FR-5 被拒后身份必须保持有效");

        borrow = FontAggregateBorrow();

        Check(FontSourceRegistryTestAccess::Clear(registry),
              "FR-5 借用归还后整表关闭必须成功");
        Check(!registry.IsAlive(h), "FR-5 关闭后身份必须失效");
        Check(registry.LiveCount() == 0, "FR-5 关闭后不得有存活聚合体");

        // 关闭后可复用：重建存储并绑定新域
        const FontAggregateHandle again = registry.RequestFontSource(ProbeFontName(), 16);

        Check(again.IsValid() && !(again == h), "FR-5 关闭后同键必须能重新请求（新代际）");

        registry.RequestRelease(again);
    }

    // ── FR-6：直连源接管 ───────────────────────────────────────────────────
    void TestAdoptDirectSource()
    {
        g_phase = 5;

        FontSourceRegistry registry;

        MonoBitmapFontSource *mono = new MonoBitmapFontSource(8, 8);

        if (!Check(mono->Init(OS_TEXT("res/font/FM-T-437.F08")),
                   "FR-6 点阵字体必须可加载（测试环境依赖）"))
        {
            DestroyUnadoptedDataSource(mono);
            return;
        }

        const FontAggregateHandle h = registry.AdoptDirectSource(mono, "FR6Mono");

        if (!Check(h.IsValid(), "FR-6 直连源必须成功接管"))
        {
            DestroyUnadoptedDataSource(mono);
            return;
        }

        Check(registry.LiveCount() == 1, "FR-6 接管后必须登记一个聚合体");

        {
            FontAggregateBorrow borrow = registry.Borrow(h);

            Check(borrow && borrow->GetCharHeight() == 8, "FR-6 接管后聚合体必须可用");
        }

        Check(registry.RequestRelease(h), "FR-6 释放必须受理");
        Check(registry.LiveCount() == 0, "FR-6 释放后聚合体必须回收（数据源随之销毁）");

        // 同一标签可重新接管（旧聚合体已回收）
        MonoBitmapFontSource *mono2 = new MonoBitmapFontSource(8, 8);

        if (!Check(mono2->Init(OS_TEXT("res/font/FM-T-437.F08")),
                   "FR-6 第二次点阵字体必须可加载"))
        {
            DestroyUnadoptedDataSource(mono2);
            return;
        }

        const FontAggregateHandle h2 = registry.AdoptDirectSource(mono2, "FR6Mono");

        Check(h2.IsValid() && !(h2 == h), "FR-6 标签回收后可重新接管（新代际）");

        registry.RequestRelease(h2);
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestFontSourceRegistry"));

    TestIdentityAndKeyIsolation();
    TestBorrowProtectsPayload();
    TestCloseArbitration();
    TestAdoptDirectSource();
    TestAdoptionFailureOwnership();

    GLogInfo(u8"=== TestFontSourceRegistry: %d 通过, %d 失败 ===", g_passed, g_failed);

    if (g_failed != 0)
        GLogError(u8"TestFontSourceRegistry 失败阶段号：%d", g_phase);

    return (g_failed == 0) ? 0 : (g_phase != 0 ? g_phase : 1);
}
