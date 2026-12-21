// TestResourceLifecycleSnapshot.cpp —— B07：生命周期诊断快照
//
// 用 B02/B03/B04/B06 的基础组件构造真实状态，再验证快照：
//   D1 字段掩码只声明真的观测过的字段，未观测不得读成“没有”；
//   D2 任一数据源非 Complete ⇒ IsComplete() 为假；全部 Complete 且无截断才为真；
//   D3 容量耗尽显式截断，不伪装已采集；
//   D4 退休中/证据 Pending/Unknown/阻塞原因分别可计数；
//   D5 估算字节原样保留，不冒充实测；
//   D6 描述文本包含覆盖度与截断标记。

#include <hgl/core/ResourceLifecycleSnapshot.h>

#include <cstring>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>

#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    using GeoMap = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using Holds  = ResourceHolderRegistry<GeometryAssetTag>;
    using Book   = ResourceRetireBook<GeometryAssetTag>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceLifecycleSnapshot 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    void SetAllComplete(ResourceLifecycleSnapshotBuilder &builder,
                        const SnapshotCoverage value = SnapshotCoverage::Complete)
    {
        for (uint32 i = 0; i < static_cast<uint32>(SnapshotSource::Count); ++i)
            builder.SetCoverage(static_cast<SnapshotSource>(i), value);
    }

    // ── D1/D2/D5：字段掩码与覆盖度 ──────────────────────────────────────
    void TestFieldMaskAndCoverage()
    {
        GeoMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        Payload payload;
        const GeometryHandle handle = map.Acquire(&payload);
        Check(handle.IsValid(), "D1 前置：身份必须有效");

        Holds holds;
        ResourceHolderShare<GeometryAssetTag> share_a, share_b;
        Check(holds.Acquire(handle, share_a) == HolderAcquireStatus::Ok, "D1 前置：份额必须取得");
        Check(holds.Acquire(handle, share_b) == HolderAcquireStatus::Ok, "D1 前置：份额必须取得");

        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "D1 前置：退休必须受理");

        ResourceLifecycleRow row;
        row.ref      = ResourceRef::Of(handle);
        row.fields   = SnapshotField_Holders | SnapshotField_Retirement | SnapshotField_Dependents;
        row.holders  = holds.Count(handle);
        row.retiring = book.IsClosing(handle);
        row.dependents = graph.DependentCount(row.ref);
        row.blocked_reason = "awaiting-gpu-evidence";

        // 未观测字段：既没有掩码，也不得被断言为“没有”。
        Check((row.fields & SnapshotField_Evidence) == 0, "D1 未观测证据不得置掩码");
        Check(row.evidence == SnapshotEvidence::NotObserved, "D1 未观测证据必须保持 NotObserved");

        ResourceLifecycleSnapshotBuilder builder;
        SetAllComplete(builder, SnapshotCoverage::Sampled);
        builder.SetCoverage(SnapshotSource::Lifecycle, SnapshotCoverage::Absent);

        Check(builder.AddRow(row), "D1 行必须可加入");
        const auto snap = builder.Build();

        Check(snap.rows.GetCount() == 1, "D1 必须保留一行");
        Check(snap.holders_total == 2, "D1 持有份额合计必须为 2");
        Check(snap.retiring_rows == 1, "D1 退休中行数必须可计");
        Check(snap.blocked_rows == 1, "D1 阻塞行数必须可计");
        Check(!snap.IsComplete(), "D2 存在 Absent/Sampled 时不得报完整");

        ResourceLifecycleSnapshotBuilder complete_builder;
        SetAllComplete(complete_builder);
        ResourceLifecycleRow complete_row = row;
        complete_row.fields = SnapshotField_Lifecycle | SnapshotField_Residency |
                              SnapshotField_Holders | SnapshotField_Borrows |
                              SnapshotField_Dependents | SnapshotField_Retirement |
                              SnapshotField_Evidence | SnapshotField_Bytes;
        complete_row.lifecycle = ResourceState::Alive;
        complete_row.evidence = SnapshotEvidence::Empty;
        Check(complete_builder.AddRow(complete_row), "D2 行必须可加入");
        Check(complete_builder.Build().IsComplete(), "D2 全部 Complete 且无截断才可报完整");

        Check(row.bytes_estimated, "D5 估算标记必须默认保留");
        Check(row.logical_bytes == 0, "D5 未提供字节时不得伪造占用");
    }

    // ── D3/D4/D6：容量、未知证据与描述 ─────────────────────────────────
    void TestCapacityAndEvidence()
    {
        ResourceLifecycleSnapshotBuilder builder(1);

        ResourceLifecycleRow pending;
        pending.ref     = ResourceRef(1, 7);
        pending.fields  = SnapshotField_Evidence;
        pending.evidence = SnapshotEvidence::Pending;

        ResourceLifecycleRow unknown;
        unknown.ref      = ResourceRef(2, 7);
        unknown.fields   = SnapshotField_Evidence;
        unknown.evidence = SnapshotEvidence::Unknown;

        Check(builder.AddRow(pending), "D3 容量内必须成功");
        Check(!builder.AddRow(unknown), "D3 超容量必须显式失败");
        Check(builder.TruncatedCount() == 1, "D3 截断必须可归因");

        const auto snap = builder.Build();
        Check(snap.rows.GetCount() == 1, "D3 不得返回未加入的行");
        Check(snap.rows_truncated == 1, "D3 快照必须保留截断标记");
        Check(!snap.IsComplete(), "D3 截断时不得报完整");
        Check(snap.evidence_pending == 1, "D4 Pending 必须可计");
        Check(snap.evidence_unknown == 0, "D4 未加入的 Unknown 不得计入");

        const AnsiString text = ResourceLifecycleSnapshotBuilder::Describe(snap);
        Check(strstr(text.c_str(), "truncated=1") != nullptr, "D6 描述必须包含截断");
        Check(strstr(text.c_str(), "evidence_pending=1") != nullptr, "D6 描述必须包含证据统计");
        Check(strstr(text.c_str(), "complete=0") != nullptr, "D6 描述必须如实标记不完整");

        // Unknown 单独成行时计入 unknown，而不是被折成 Pending。
        ResourceLifecycleSnapshotBuilder second(2);
        second.AddRow(unknown);
        Check(second.Build().evidence_unknown == 1, "D4 Unknown 必须单独计数");
    }

    // ── D2：源不可用不得报完整，且已降级不得被后来的采集器抬回 ───────────
    void TestUnavailableSource()
    {
        ResourceLifecycleSnapshotBuilder builder;
        SetAllComplete(builder);
        builder.SetCoverage(SnapshotSource::Evidence, SnapshotCoverage::Unavailable);

        Check(!builder.Build().IsComplete(), "D2 数据源不可用时不得报完整");

        // 保守汇合：降级之后不得被另一个采集器抬回 Complete。
        builder.SetCoverage(SnapshotSource::Evidence, SnapshotCoverage::Complete);
        Check(builder.CoverageOf(SnapshotSource::Evidence) == SnapshotCoverage::Unavailable,
              "D2 已降级的来源不得被抬回 Complete（保守汇合）");
        Check(!builder.Build().IsComplete(), "D2 抬回尝试不得让快照报完整");
    }

    // ── D7：多采集器对同一数据源的覆盖度必须保守汇合 ──────────────────────
    //
    // 反例形态：采集器 A 已如实降级为 Sampled/Unavailable，采集器 B 随后
    // 声明 Complete —— 旧实现直接覆盖，快照于是谎称「完整」。正确语义是
    // 「首次设置给出本次基线，之后只许降不许升」。
    void TestMultiCollectorCoverageMerge()
    {
        // 7a：先完整后降级 ⇒ 取降级。
        {
            ResourceLifecycleSnapshotBuilder builder;
            builder.SetCoverage(SnapshotSource::Borrows, SnapshotCoverage::Complete);
            builder.SetCoverage(SnapshotSource::Borrows, SnapshotCoverage::Sampled);
            Check(builder.CoverageOf(SnapshotSource::Borrows) == SnapshotCoverage::Sampled,
                  "D7 后续降级必须覆盖先前声明的完整");
        }

        // 7b：先降级后完整 ⇒ 保持降级（不得抬升）。
        {
            ResourceLifecycleSnapshotBuilder builder;
            builder.SetCoverage(SnapshotSource::Borrows, SnapshotCoverage::Sampled);
            builder.SetCoverage(SnapshotSource::Borrows, SnapshotCoverage::Complete);
            Check(builder.CoverageOf(SnapshotSource::Borrows) == SnapshotCoverage::Sampled,
                  "D7 已降级的来源不得被抬回完整");
        }

        // 7c：Unavailable 与 Sampled 之间同样取更差者。
        {
            ResourceLifecycleSnapshotBuilder builder;
            builder.SetCoverage(SnapshotSource::Evidence, SnapshotCoverage::Sampled);
            builder.SetCoverage(SnapshotSource::Evidence, SnapshotCoverage::Unavailable);
            Check(builder.CoverageOf(SnapshotSource::Evidence) == SnapshotCoverage::Unavailable,
                  "D7 不可用必须压过采样");

            builder.SetCoverage(SnapshotSource::Evidence, SnapshotCoverage::Sampled);
            Check(builder.CoverageOf(SnapshotSource::Evidence) == SnapshotCoverage::Unavailable,
                  "D7 采样不得把不可用抬回");
        }

        // 7d：重复声明同一值必须幂等，且不改变其他来源。
        {
            ResourceLifecycleSnapshotBuilder builder;
            builder.SetCoverage(SnapshotSource::Lifecycle, SnapshotCoverage::Complete);
            builder.SetCoverage(SnapshotSource::Lifecycle, SnapshotCoverage::Complete);
            Check(builder.CoverageOf(SnapshotSource::Lifecycle) == SnapshotCoverage::Complete,
                  "D7 重复声明 Complete 必须幂等");
            Check(builder.CoverageOf(SnapshotSource::Holders) == SnapshotCoverage::Absent,
                  "D7 汇合不得波及其他未声明来源");
        }
    }

    void TestUnobservedFieldsNotAggregated()
    {
        ResourceLifecycleSnapshotBuilder builder;
        SetAllComplete(builder);
        ResourceLifecycleRow row;
        row.fields = SnapshotField_Lifecycle;
        row.retiring = true;
        row.evidence = SnapshotEvidence::Pending;
        row.holders = 11;
        row.dependents = 12;
        Check(builder.AddRow(row), "前置：加入部分观测行");

        const auto snapshot = builder.Build();
        Check(snapshot.retiring_rows == 0 && snapshot.evidence_pending == 0 &&
              snapshot.holders_total == 0 && snapshot.dependents_total == 0,
              "未观测字段不得参与聚合");
        Check(snapshot.coverage[static_cast<uint32>(SnapshotSource::Retirement)] ==
              SnapshotCoverage::Sampled, "缺少字段时不得报告该源完整");
        Check(!snapshot.IsComplete(), "缺少字段时快照不得报告完整");

        ResourceLifecycleSnapshotBuilder unknown_builder;
        SetAllComplete(unknown_builder);
        ResourceLifecycleRow unknown_row;
        unknown_row.fields = SnapshotField_Evidence;
        unknown_row.evidence = SnapshotEvidence::NotObserved;
        Check(unknown_builder.AddRow(unknown_row), "前置：加入未观测证据");
        const auto unknown = unknown_builder.Build();
        Check(unknown.coverage[static_cast<uint32>(SnapshotSource::Evidence)] ==
              SnapshotCoverage::Sampled, "NotObserved 不得视为完整证据");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceLifecycleSnapshot"));

    TestFieldMaskAndCoverage();
    TestCapacityAndEvidence();
    TestUnavailableSource();
    TestMultiCollectorCoverageMerge();
    TestUnobservedFieldsNotAggregated();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceLifecycleSnapshot: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceLifecycleSnapshot: %d 项全部通过 ===", g_passed);
    return 0;
}
