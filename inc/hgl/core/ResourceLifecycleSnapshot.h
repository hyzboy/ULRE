#pragma once

/**
 * ResourceLifecycleSnapshot —— 资源生命周期诊断快照（阶段 B07）。
 *
 * `ResourceTelemetryLedger` 回答「每个大类有多少活着的槽位」；本文件回答
 * 「**这一条**资源现在处于什么生命周期/驻留状态、被谁持有、被什么阻塞、
 * 证据覆盖到什么程度」。两者互补，不互相替代：
 *
 *   · 账本按 kind 聚合计数；快照按资源逐行记录可行动状态；
 *   · 账本字段只来自槽表；快照字段可以来自持有份额、依赖图、退休簿、
 *     驻留描述和证据汇合，但**每个字段都必须标明是否真的观测到**。
 *
 * 三条纪律：
 *   1. **不伪装完整**：每个数据源有独立覆盖度（Absent/Sampled/Complete/
 *      Unavailable）；任一源非 Complete ⇒ `IsComplete()` 为假。行内用字段掩码
 *      标明哪些值有效，未观测的字段不得被读成 0 即“没有”。
 *   2. **只读且有界**：构建器容量固定，超出显式 `truncated`；不做 GPU 等待、
 *      不做读回、不改变任何资源状态。
 *   3. **区分真实/估算/未知**：`bytes_estimated` 原样保留；估算字节不得冒充
 *      显存实测。阻塞原因只存静态字面量，不持有资源内存。
 *
 * 线程契约：由拥有者线程按其既有锁序采集；构建器本身不加锁，不跨线程共享。
 *
 * 严禁 STL。
 */

#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceLifecycle.h>
#include <hgl/core/ResourceResidency.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    /// 快照数据源。
    enum class SnapshotSource : uint8
    {
        Lifecycle = 0,
        Residency,
        Holders,
        Borrows,
        Dependencies,
        Retirement,
        Evidence,
        Bytes,

        Count
    };

    inline const char * GetSnapshotSourceName(const SnapshotSource source) noexcept
    {
        switch (source)
        {
            case SnapshotSource::Lifecycle:    return "lifecycle";
            case SnapshotSource::Residency:    return "residency";
            case SnapshotSource::Holders:      return "holders";
            case SnapshotSource::Borrows:      return "borrows";
            case SnapshotSource::Dependencies: return "dependencies";
            case SnapshotSource::Retirement:   return "retirement";
            case SnapshotSource::Evidence:     return "evidence";
            case SnapshotSource::Bytes:        return "bytes";
            default:                           return "unknown";
        }
    }

    /// 数据源覆盖度。
    enum class SnapshotCoverage : uint8
    {
        Absent = 0,    ///< 本次没有采集该源（未知，不是“没有”）
        Sampled,       ///< 只采集了部分资源/部分字段
        Complete,      ///< 该源对纳入快照的全部资源都已观测
        Unavailable,   ///< 该源本身不可用（设备缺失/模块未初始化）
    };

    inline const char * GetSnapshotCoverageName(const SnapshotCoverage coverage) noexcept
    {
        switch (coverage)
        {
            case SnapshotCoverage::Absent:      return "Absent";
            case SnapshotCoverage::Sampled:     return "Sampled";
            case SnapshotCoverage::Complete:    return "Complete";
            case SnapshotCoverage::Unavailable: return "Unavailable";
        }
        return "Unknown";
    }

    /// 证据汇合状态（与 `hgl::render::vulkan::UseEvidenceState` 对齐；core 不依赖 vk）。
    enum class SnapshotEvidence : uint8
    {
        NotObserved = 0,
        Empty,
        Pending,
        Complete,
        Unknown,
    };

    inline const char * GetSnapshotEvidenceName(const SnapshotEvidence evidence) noexcept
    {
        switch (evidence)
        {
            case SnapshotEvidence::NotObserved: return "NotObserved";
            case SnapshotEvidence::Empty:       return "Empty";
            case SnapshotEvidence::Pending:     return "Pending";
            case SnapshotEvidence::Complete:    return "Complete";
            case SnapshotEvidence::Unknown:     return "Unknown";
        }
        return "Unknown";
    }

    /// 行内字段掩码：只有置位的字段才真的被观测过。
    enum SnapshotField : uint32
    {
        SnapshotField_Lifecycle    = 1u << 0,
        SnapshotField_Residency    = 1u << 1,
        SnapshotField_Holders      = 1u << 2,
        SnapshotField_Borrows      = 1u << 3,
        SnapshotField_Dependents   = 1u << 4,
        SnapshotField_Retirement   = 1u << 5,
        SnapshotField_Evidence     = 1u << 6,
        SnapshotField_Bytes        = 1u << 7,
    };

    struct ResourceLifecycleRow
    {
        ResourceRef       ref;
        uint32            fields = 0;          ///< SnapshotField 位掩码

        ResourceState     lifecycle = ResourceState::Invalid;
        CpuResidency      cpu       = CpuResidency::MetaOnly;
        GpuResidency      gpu       = GpuResidency::Absent;

        uint32            holders   = 0;
        uint32            borrows   = 0;
        uint32            dependents= 0;

        bool              retiring  = false;
        SnapshotEvidence  evidence  = SnapshotEvidence::NotObserved;

        uint64            logical_bytes = 0;
        bool              bytes_estimated = true;

        const char *      blocked_reason = "";  ///< 静态字面量；空串表示未报告
    };

    inline uint32 SnapshotFieldsFor(const SnapshotSource source) noexcept
    {
        switch (source)
        {
            case SnapshotSource::Lifecycle:    return SnapshotField_Lifecycle;
            case SnapshotSource::Residency:    return SnapshotField_Residency;
            case SnapshotSource::Holders:      return SnapshotField_Holders;
            case SnapshotSource::Borrows:      return SnapshotField_Borrows;
            case SnapshotSource::Dependencies: return SnapshotField_Dependents;
            case SnapshotSource::Retirement:   return SnapshotField_Retirement;
            case SnapshotSource::Evidence:     return SnapshotField_Evidence;
            case SnapshotSource::Bytes:        return SnapshotField_Bytes;
            default:                           return 0;
        }
    }

    class ResourceLifecycleSnapshotBuilder
    {
    public:

        static constexpr uint32 kDefaultCapacity = 1024;
        static constexpr uint32 kSourceCount = static_cast<uint32>(SnapshotSource::Count);

        struct Snapshot
        {
            ValueArray<ResourceLifecycleRow> rows;

            SnapshotCoverage coverage[kSourceCount];

            uint32 row_capacity   = 0;
            uint32 rows_truncated = 0;   ///< 因容量被拒的行数（不伪装已采集）

            uint32 retiring_rows     = 0;
            uint32 evidence_pending  = 0;
            uint32 evidence_unknown  = 0;
            uint32 blocked_rows      = 0;   ///< 有非空 blocked_reason
            uint64 holders_total     = 0;
            uint64 dependents_total  = 0;

            bool IsComplete() const noexcept
            {
                for (uint32 i = 0; i < kSourceCount; ++i)
                    if (coverage[i] != SnapshotCoverage::Complete)
                        return false;

                return rows_truncated == 0;
            }
        };

    private:

        ValueArray<ResourceLifecycleRow> rows;
        SnapshotCoverage coverage[kSourceCount];
        bool             coverage_assigned[kSourceCount];
        uint32 capacity_limit = kDefaultCapacity;
        uint32 truncated_rows = 0;

        /// 覆盖度好坏次序：Complete 最好、Absent 最差。汇合只会取更差者。
        static uint8 CoverageRank(const SnapshotCoverage value) noexcept
        {
            switch (value)
            {
                case SnapshotCoverage::Complete:    return 3;
                case SnapshotCoverage::Sampled:     return 2;
                case SnapshotCoverage::Unavailable: return 1;
                case SnapshotCoverage::Absent:      return 0;
                default:                            return 0;
            }
        }

    public:

        ResourceLifecycleSnapshotBuilder()
        {
            for (uint32 i = 0; i < kSourceCount; ++i)
            {
                coverage[i]          = SnapshotCoverage::Absent;
                coverage_assigned[i] = false;
            }
        }

        explicit ResourceLifecycleSnapshotBuilder(const uint32 capacity)
            : ResourceLifecycleSnapshotBuilder()
        {
            capacity_limit = capacity == 0 ? kDefaultCapacity : capacity;
        }

        /**
         * 设置某数据源本次的覆盖度 —— **保守汇合**。
         *
         * 同一数据源可能被多个采集器分别观测（例如两个字体源都报告借用），
         * 因此后一次声明**不得**把已降级的来源抬回更完整：
         *   - 首次设置给出本次基线（允许从初值 Absent 抬到一个真实结论）；
         *   - 之后只许降到更差的等级（Complete > Sampled > Unavailable > Absent）。
         *
         * 这防止「采集器 A 如实降级、采集器 B 随后声称完整」把快照粉饰成完整。
         * 需要开始新一轮采集时请新建 builder（它按快照构造，不是跨帧累加器）。
         */
        void SetCoverage(const SnapshotSource source, const SnapshotCoverage value) noexcept
        {
            const uint32 index = static_cast<uint32>(source);

            if (index >= kSourceCount)
                return;

            if (!coverage_assigned[index])
            {
                coverage[index]          = value;
                coverage_assigned[index] = true;
                return;
            }

            if (CoverageRank(value) < CoverageRank(coverage[index]))
                coverage[index] = value;
        }

        SnapshotCoverage CoverageOf(const SnapshotSource source) const noexcept
        {
            const uint32 index = static_cast<uint32>(source);
            return index < kSourceCount ? coverage[index] : SnapshotCoverage::Absent;
        }

        /**
         * 追加一行。
         *
         * 容量满 ⇒ 返回 false 且 `truncated_rows` 递增；调用方必须把截断计入
         * 覆盖度/报告，不能用“已采集”掩盖缺少的行。
         */
        bool AddRow(const ResourceLifecycleRow &row)
        {
            if (static_cast<uint32>(rows.GetCount()) >= capacity_limit)
            {
                ++truncated_rows;
                return false;
            }

            try
            {
                rows.Reserve(rows.GetCount() + 1);
            }
            catch (...)
            {
                ++truncated_rows;
                return false;
            }

            try
            {
                rows.Add(row);
            }
            catch (...)
            {
                ++truncated_rows;
                return false;
            }

            return true;
        }

        uint32 RowCount() const noexcept { return static_cast<uint32>(rows.GetCount()); }

        uint32 TruncatedCount() const noexcept { return truncated_rows; }

        Snapshot Build() const
        {
            Snapshot snapshot;

            for (uint32 i = 0; i < kSourceCount; ++i)
                snapshot.coverage[i] = coverage[i];

            snapshot.row_capacity   = capacity_limit;
            snapshot.rows_truncated = truncated_rows;

            try
            {
                snapshot.rows.Reserve(rows.GetCount());
            }
            catch (...)
            {
                // 预留失败：如实报告全部行不可用，而不是返回半份数据。
                snapshot.rows_truncated += static_cast<uint32>(rows.GetCount());
                return snapshot;
            }

            for (int i = 0; i < rows.GetCount(); ++i)
            {
                const ResourceLifecycleRow &row = rows[i];

                snapshot.rows.Add(row);

                for (uint32 source = 0; source < kSourceCount; ++source)
                {
                    if (snapshot.coverage[source] != SnapshotCoverage::Complete)
                        continue;

                    const SnapshotSource kind = static_cast<SnapshotSource>(source);
                    if ((row.fields & SnapshotFieldsFor(kind)) == 0 ||
                        (kind == SnapshotSource::Evidence &&
                         row.evidence == SnapshotEvidence::NotObserved))
                        snapshot.coverage[source] = SnapshotCoverage::Sampled;
                }

                if ((row.fields & SnapshotField_Retirement) && row.retiring)
                    ++snapshot.retiring_rows;

                if ((row.fields & SnapshotField_Evidence) &&
                    row.evidence == SnapshotEvidence::Pending)
                    ++snapshot.evidence_pending;

                if ((row.fields & SnapshotField_Evidence) &&
                    row.evidence == SnapshotEvidence::Unknown)
                    ++snapshot.evidence_unknown;

                if (row.blocked_reason && row.blocked_reason[0] != 0)
                    ++snapshot.blocked_rows;

                if (row.fields & SnapshotField_Holders)
                    snapshot.holders_total += row.holders;
                if (row.fields & SnapshotField_Dependents)
                    snapshot.dependents_total += row.dependents;
            }

            return snapshot;
        }

        /// 单行摘要（无分配逐行，仅在拼接结果时分配）。
        static AnsiString Describe(const Snapshot &snapshot)
        {
            AnsiString text;

            text += "rows=";
            text += AnsiString::numberOf(static_cast<uint>(snapshot.rows.GetCount()));

            text += " truncated=";
            text += AnsiString::numberOf(static_cast<uint>(snapshot.rows_truncated));

            text += " retiring=";
            text += AnsiString::numberOf(static_cast<uint>(snapshot.retiring_rows));

            text += " evidence_pending=";
            text += AnsiString::numberOf(static_cast<uint>(snapshot.evidence_pending));

            text += " evidence_unknown=";
            text += AnsiString::numberOf(static_cast<uint>(snapshot.evidence_unknown));

            text += " complete=";
            text += snapshot.IsComplete() ? "1" : "0";

            for (uint32 i = 0; i < kSourceCount; ++i)
            {
                text += " ";
                text += GetSnapshotSourceName(static_cast<SnapshotSource>(i));
                text += "=";
                text += GetSnapshotCoverageName(snapshot.coverage[i]);
            }

            return text;
        }
    };//class ResourceLifecycleSnapshotBuilder
}//namespace hgl
