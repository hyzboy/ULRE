// TestFontSourceRetirement.cpp —— B08：字体缓存的可靠退休与关闭准入
//
// 以真实进程级字体缓存（有借用/身份/推迟销毁的既有机制）验证新基础组件的接线：
//   R1 受理释放立即进入 Closing，不等待引用/借用；
//   R2 Closing 身份不再作为缓存命中，新持有者拿到新代际；
//   R3 既有聚合体/借用仍可完成工作，不被提前失效；
//   R4 借用归还后泵动自动收割，旧载荷恰好回收一次；
//   R5 已消亡身份不得被受理成“待退休”；
//   R6 快照如实标注覆盖度：已接线源 Complete，未接线源 Absent，IsComplete 为假。
//
// 字体在本机不可用时明确跳过（退出码 77），不伪装通过。

#include <hgl/scene/font/FontSource.h>
#include <hgl/core/ResourceLifecycleSnapshot.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_passed = 0;
    int g_failed = 0;
    bool g_skipped = false;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestFontSourceRetirement 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    void TestSwitchDrainsReleasedBorrow()
    {
        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32 kLatinSize = 32;
        constexpr uint32 kCjkSize   = 36;

        CloseFontSourceCache();

        FontSourceLease holder = CreateFontSource(kFont, kLatinSize);

        if (!holder)
        {
            g_skipped = true;
            GLogWarning(u8"R8 跳过：本机无法创建测试字体（%ls %u）", kFont, kLatinSize);
            return;
        }

        const FontHandle latin = FindFontSourceHandle(Font(kFont, 0, kLatinSize));
        const FontHandle cjk = AcquireFontSourceHandle(Font(kFont, 0, kCjkSize));

        if (!latin.IsValid() || !cjk.IsValid() || cjk == latin)
        {
            g_skipped = true;
            GLogWarning(u8"R8 跳过：本机无法创建第二个测试字体（%ls %u）", kFont, kCjkSize);
            return;
        }

        holder->AddCJK(cjk);

        const u32char cjk_char = 0x4E2D;
        const u32char latin_char = U'A';

        if (!Check(holder->GetCLA(cjk_char) != nullptr, "R8 前置：CJK 字符必须可排版"))
        {
            CloseFontSourceCache();
            return;
        }

        Check(RequestReleaseFontSource(cjk) == RetireAcceptStatus::Accepted,
              "R8 聚合体借用期间必须受理释放");

        // 聚合体为当前 CJK 源持有消费者份额 ⇒ 退休被拒是契约要求（份额=仍在使用）。
        // 请求必须保留在簿里，载荷更不得提前销毁。
        Check(IsFontSourceHandleAlive(cjk), "R8 份额在世时身份不得提前失效");
        Check(PendingFontSourceRetirementCount() == 1, "R8 拒退请求必须保留在待退休簿");
        Check(PendingFontSourceDestroyCount() == 0,
              "R8 借用未归还不能提前销毁载荷");

        // 聚合体切回缺省源：这只是排版层切换，`AddCJK` 为每个 Unicode 块登记的
        // 消费者份额仍然有效，因此退休继续被拒。
        Check(holder->GetCLA(latin_char) != nullptr, "R8 必须能切换到仍存活的缺省源");
        Check(IsFontSourceHandleAlive(cjk), "R8 切换后登记份额仍有效时身份不得失效");
        Check(PendingFontSourceRetirementCount() == 1, "R8 切换本身不得丢责任");

        // 聚合体销毁 ⇒ 份额与借用一起归还。份额归还钩子只做受理（避免在归还栈内
        // 重入执行器），推进交给显式泵动。
        holder = FontSourceLease();
        PumpFontSourceRetirement();

        Check(!IsFontSourceHandleAlive(cjk), "R8 份额归还后身份必须失效");
        Check(PendingFontSourceDestroyCount() == 0,
              "R8 聚合体归还并泵动后载荷必须已收割");
        Check(PendingFontSourceRetirementCount() == 0,
              "R8 聚合体归还后不得残留未完成的退休请求");

        holder = FontSourceLease();
        CloseFontSourceCache();
    }

    void TestBorrowReturnDrainsImmediately()
    {
        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32 kSize = 34;

        CloseFontSourceCache();

        const FontHandle handle = AcquireFontSourceHandle(Font(kFont, 0, kSize));

        if (!handle.IsValid())
        {
            g_skipped = true;
            GLogWarning(u8"R10 跳过：本机无法创建测试字体（%ls %u）", kFont, kSize);
            return;
        }

        {
            FontSourceBorrow borrow = BorrowFontSource(handle);
            if (!Check(borrow.IsValid(), "R10 前置：借用必须成功"))
            {
                CloseFontSourceCache();
                return;
            }

            Check(ReleaseFontSource(handle), "R10 借用中释放必须受理");
            Check(!IsFontSourceHandleAlive(handle), "R10 释放后身份必须失效");
            Check(PendingFontSourceDestroyCount() == 0,
                  "R10 借用未归还时不得提前销毁");
        }

        // 没有显式 Drain/Pump：归还本身就是收割信号。
        Check(PendingFontSourceDestroyCount() == 0,
              "R10 借用归还后必须当场收割，不依赖后续帧");

        CloseFontSourceCache();
    }

    void TestRetirePath()
    {
        constexpr const os_char *kFont = OS_TEXT("微软雅黑");
        constexpr uint32 kSize = 35;

        CloseFontSourceCache();

        const Font fnt(kFont, 0, kSize);
        const FontHandle first = AcquireFontSourceHandle(fnt);

        if (!first.IsValid())
        {
            g_skipped = true;
            GLogWarning(u8"TestFontSourceRetirement 跳过：本机无法创建测试字体（%ls %u）",
                        kFont, kSize);
            return;
        }

        // 聚合体持有一份对缺省源的借用；它必须能在 Closing 期间继续工作。
        FontSourceLease holder = CreateFontSource(kFont, kSize);
        Check(holder && holder->GetCharHeight() > 0, "R3 前置：聚合体必须可用");

        Check(PendingFontSourceRetirementCount() == 0, "R1 初始不得有待退休请求");

        Check(FindFontSourceHandle(fnt) == first, "R1 前置：缓存必须命中同一身份");

        const RetireAcceptStatus accept = RequestReleaseFontSource(first);

        if (accept != RetireAcceptStatus::Accepted)
            GLogError(u8"R1 受理失败: %s", GetRetireAcceptStatusName(accept));
        Check(accept == RetireAcceptStatus::Accepted, "R1 受理必须成功");

        // 6503fcee7 起：份额回答「谁还在用」（缓存保留 + 聚合体持有），仍有在世份额
        // 就不得整体退休。此时请求必须**保留在簿里**（责任不丢），身份保持存活。
        Check(IsFontSourceHandleAlive(first), "R1 份额在世时身份不得提前失效");
        Check(PendingFontSourceRetirementCount() == 1, "R1 拒退请求必须保留在待退休簿");

        // 既有聚合体仍在使用旧载荷。
        Check(holder->GetCharHeight() > 0, "R3 份额在世期间既有聚合体必须仍可工作");

        // 另一路只取借用（借用不是份额）：它不阻塞退休，只把载荷推进到推迟态。
        FontSourceBorrow borrow = BorrowFontSource(first);
        Check(borrow.IsValid(), "R3 前置：借用必须成功");

        // 归还聚合体份额 ⇒ 只剩借用，退休可以执行：身份先失效，载荷等借用归还。
        holder = FontSourceLease();
        PumpFontSourceRetirement();

        Check(!IsFontSourceHandleAlive(first), "R1 份额归还后身份必须失效");
        Check(PendingFontSourceRetirementCount() == 0, "R1 已执行请求不得残留");
        Check(!FindFontSourceHandle(fnt).IsValid(), "R2 已退休身份不得被按名命中");

        // 新持有者必须拿到新代际，旧身份不会被复活。
        const FontHandle second = AcquireFontSourceHandle(fnt);
        Check(second.IsValid(), "R2 必须能为新持有者创建新身份");
        Check(second != first, "R2 新代际不得复用已受理的旧身份");

        ResourceLifecycleSnapshotBuilder deferred_builder;
        const uint32 deferred_rows = AppendFontSourceLifecycleSnapshot(deferred_builder);
        Check(deferred_builder.CoverageOf(SnapshotSource::Lifecycle) == SnapshotCoverage::Complete,
              "R3 已列举借用中的已失效载荷时必须声明完整覆盖");

        const auto deferred_snap = deferred_builder.Build();
        bool found_deferred = false;
        for (int i = 0; i < deferred_snap.rows.GetCount(); ++i)
        {
            const ResourceLifecycleRow &row = deferred_snap.rows[i];

            if (row.ref.Index() != first.Index() || row.ref.high != first.Domain())
                continue;

            found_deferred = true;
            Check(row.lifecycle == ResourceState::WaitingUses,
                  "R3 失效但等借用归还的载荷必须报 WaitingUses");
            Check(row.borrows >= 1, "R3 该行必须带未归还借用数");
            Check(row.blocked_reason &&
                  hgl::strcmp(row.blocked_reason, "font-deferred-borrow") == 0,
                  "R3 阻塞原因必须归因为推迟借用");
        }
        Check(deferred_rows >= 1 && found_deferred,
              "R3 快照必须包含仍在推迟表中的已失效载荷");

        // 归还借用 → 泵动收割。
        borrow = FontSourceBorrow();
        Check(PumpFontSourceRetirement() == 0, "R4 收割不计作新退休");
        Check(PendingFontSourceDestroyCount() == 0, "R4 借用归还后载荷必须被收割");
        Check(!IsFontSourceHandleAlive(first), "R4 旧身份必须保持失效");

        // 已消亡身份不得被受理。
        Check(RequestReleaseFontSource(first) == RetireAcceptStatus::RejectedInvalid,
              "R5 已消亡身份不得受理为待退休");
        Check(PendingFontSourceRetirementCount() == 0, "R5 拒绝不得留下记录");

        // 无借用的正常退休。
        Check(RequestReleaseFontSource(second) == RetireAcceptStatus::Accepted,
              "R1 无借用时受理必须成功");
        Check(!IsFontSourceHandleAlive(second), "R1 无借用时必须当场完成");
        Check(PendingFontSourceDestroyCount() == 0, "R1 无借用不得遗留推迟载荷");
        Check(PendingFontSourceRetirementCount() == 0, "R1 请求必须已收敛");

        // 快照：只声明已接线的源。
        const FontHandle live = AcquireFontSourceHandle(fnt);
        Check(live.IsValid(), "R6 前置：必须有存活身份");

        ResourceLifecycleSnapshotBuilder builder;
        const uint32 rows = AppendFontSourceLifecycleSnapshot(builder);
        Check(rows >= 1, "R6 必须追加存活资源行");
        Check(builder.TruncatedCount() == 0, "R6 小样本不得截断");

        const auto snap = builder.Build();
        Check(builder.CoverageOf(SnapshotSource::Lifecycle) == SnapshotCoverage::Complete,
              "R6 生命周期必须声明为 Complete");
        Check(builder.CoverageOf(SnapshotSource::Borrows) == SnapshotCoverage::Complete,
              "R6 借用必须声明为 Complete");
        Check(builder.CoverageOf(SnapshotSource::Residency) == SnapshotCoverage::Complete,
              "R6 驻留必须声明为 Complete");
        Check(builder.CoverageOf(SnapshotSource::Dependencies) == SnapshotCoverage::Complete,
              "R6 依赖（字体恒为 0）必须声明为 Complete");

        // 声明完整还不够：行必须把对应字段都交出来，否则 Build 会自我降级。
        Check(snap.coverage[static_cast<uint32>(SnapshotSource::Borrows)] == SnapshotCoverage::Complete,
              "R6 所有行都带借用字段时 Borrows 覆盖度不得自我降级");
        Check(snap.coverage[static_cast<uint32>(SnapshotSource::Lifecycle)] == SnapshotCoverage::Complete,
              "R6 生命周期覆盖度不得自我降级");
        Check(builder.CoverageOf(SnapshotSource::Holders) == SnapshotCoverage::Absent,
              "R6 未接线的持有份额必须为 Absent");
        Check(builder.CoverageOf(SnapshotSource::Evidence) == SnapshotCoverage::Absent,
              "R6 未接线的 GPU 证据必须为 Absent");
        Check(!snap.IsComplete(), "R6 未接线源存在时不得报完整");

        bool found_live = false;
        for (int i = 0; i < snap.rows.GetCount(); ++i)
        {
            const ResourceLifecycleRow &row = snap.rows[i];

            if (row.ref.high != live.Domain() || row.ref.Index() != live.Index())
                continue;

            found_live = true;
            Check(row.fields & SnapshotField_Lifecycle, "R6 行必须声明生命周期已观测");
            Check(row.lifecycle == ResourceState::Alive, "R6 存活身份必须报 Alive");
            Check(row.cpu == CpuResidency::Resident && row.gpu == GpuResidency::Absent,
                  "R6 字体必须报 CPU Resident / GPU Absent");
        }
        Check(found_live, "R6 快照必须包含刚取得的身份");

        FontDataSource *source = ResolveFontSourceForDiagnostics(live);
        Check(source != nullptr, "R7 前置：原数据源必须存在");
        if (source)
        {
            int claimant = 0;
            source->RefAcquire(&claimant);
            Check(RequestReleaseFontSource(live) == RetireAcceptStatus::Accepted,
                  "R7 有引用时退休请求必须保留");
            Check(IsFontSourceHandleAlive(live) && IsFontSourceClosing(live),
                  "R7 被引用的旧身份必须仍在世并等待");
            const FontHandle replacement = AcquireFontSourceHandle(fnt);
            Check(replacement.IsValid() && replacement != live,
                  "R7 同名替换必须取得不同身份");

            // 截断必须把本采集器声明过的**全部**来源一起降级：只降生命周期却让
            // 驻留/依赖继续报 Complete，会让“完整快照”掩盖被漏掉的行。
            {
                ResourceLifecycleSnapshotBuilder small(1);
                AppendFontSourceLifecycleSnapshot(small);

                Check(small.TruncatedCount() > 0, "R7 截断前提：至少存在两行");

                Check(small.CoverageOf(SnapshotSource::Lifecycle) == SnapshotCoverage::Sampled &&
                      small.CoverageOf(SnapshotSource::Residency) == SnapshotCoverage::Sampled &&
                      small.CoverageOf(SnapshotSource::Borrows) == SnapshotCoverage::Sampled &&
                      small.CoverageOf(SnapshotSource::Dependencies) == SnapshotCoverage::Sampled &&
                      small.CoverageOf(SnapshotSource::Retirement) == SnapshotCoverage::Sampled,
                      "R7 截断必须把本采集器声明的每个来源都降为 Sampled");
            }

            ResourceLifecycleSnapshotBuilder both_builder;
            AppendFontSourceLifecycleSnapshot(both_builder);
            const auto both = both_builder.Build();
            bool old_seen = false;
            bool new_seen = false;
            for (int i = 0; i < both.rows.GetCount(); ++i)
            {
                if (both.rows[i].ref == ResourceRef::Of(live))
                    old_seen = both.rows[i].retiring;
                if (both.rows[i].ref == ResourceRef::Of(replacement))
                    new_seen = true;
            }
            Check(old_seen && new_seen, "R7 快照必须同时包含待退休旧身份和同名新身份");
            source->RefRelease(&claimant);
        }

        CloseFontSourceCache();

        // R9：关闭后必须能重建身份域（编辑器等进程内重新初始化）。
        const FontHandle reopened = AcquireFontSourceHandle(fnt);
        Check(reopened.IsValid(), "R9 关闭后必须能重建身份域");
        Check(!IsFontSourceHandleAlive(first) && !IsFontSourceHandleAlive(live),
              "R9 重建不得复活旧域身份");
        Check(reopened != first && reopened != live, "R9 重建身份不得复用旧句柄");
        Check(RequestReleaseFontSource(reopened) == RetireAcceptStatus::Accepted,
              "R9 重建后的身份必须可正常退休");
        CloseFontSourceCache();
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestFontSourceRetirement"));

    TestSwitchDrainsReleasedBorrow();
    TestBorrowReturnDrainsImmediately();
    TestRetirePath();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestFontSourceRetirement: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    if (g_skipped)
        return 77;

    GLogInfo(u8"=== TestFontSourceRetirement: %d 项全部通过 ===", g_passed);
    return 0;
}
