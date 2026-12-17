#pragma once

/**
 * ResourceTelemetryBaseline —— 资源遥测的规范基线文本、画像聚合、落盘与逐行比对。
 *
 * 为什么需要它（rh9-metrics）：
 *   §92 交付的是「采集与比对口径 + 测试」，规范文本当时只存在于
 *   TestResourceTelemetryLedger.cpp 的测试私有函数里；生产侧没有任何设施能把一份
 *   快照写成可回归比对的基线，来源账本也还没有按大类的聚合口径（§35.3）。
 *   本头文件把那份口径提升为**生产 API**，并补上聚合、落盘与差异定位（§98.10）。
 *
 * 三条硬约束：
 *   1. 快照段的字节格式与 §92.1 的冻结形式完全一致：首行总数字段、行按 kind 数值
 *      升序、字段固定顺序、十进制无填充。字段名与顺序不得改写。
 *   2. 只读快照，不改发布时机。帧边界的统一重读由 rh8-snapshots 的 RefreshAll 承担，
 *      本设施不新增任何发布点，也不在借用归还点发布。
 *   3. 纯 HGL：字符串 / 数组 / IO / 文件系统 / 日志一律走 hgl，不引入 STL。
 *
 * 已知边界（§92.3）：规范文本按 kind 在前 kResourceBaselineKindLimit 个数值内枚举
 * 排序。ResourceKind 当前取值远小于该上界；新增大类若越过上界会静默丢行，
 * 加新 kind 时必须同步该上界。
 *
 * 线程契约：与账本一致 —— 写侧只在属主线程，本设施只消费 GetSnapshot 的值拷贝，
 * 因此可以在调试线程调用；一次基线文本的各行取自同一份快照。
 */

#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/ResourceSourceLedger.h>
#include <hgl/type/String.h>
#include <hgl/type/StringList.h>
#include <hgl/type/ValueArray.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/filesystem/Filename.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl
{
    /// 规范文本枚举 kind 的上界（已知边界，见文件头与 doc §92.3）。
    static constexpr int kResourceBaselineKindLimit = 256;

    // ── 快照段：与 §92.1 冻结形式逐字节一致 ─────────────────────────────────

    /// 单行的规范文本（22 个字段，顺序冻结）。
    inline AnsiString BuildResourceSnapshotRowText(const ResourceTelemetryLedger::Row &row)
    {
        AnsiString s;
        hgl::Sprintf(s, "kind=%d live=%u peak=%u cap=%u acq=%llu rel=%llu stale=%llu wrap=%llu rej=%llu bytes=%llu "
                        "borrowed=%u ba=%llu br=%llu brj=%llu brj_stale=%llu brj_closing=%llu "
                        "blocked=%llu deferred=%llu pending=%u peek=%llu reserved=%u reg_rej=%llu",
                    (int)row.kind, row.live, row.peak, row.capacity,
                    (unsigned long long)row.total_acquired, (unsigned long long)row.total_released,
                    (unsigned long long)row.stale_resolve, (unsigned long long)row.generation_wrap,
                    (unsigned long long)row.rejected, (unsigned long long)row.estimated_bytes,
                    row.borrowed_slots,
                    (unsigned long long)row.borrow_acquired, (unsigned long long)row.borrow_released,
                    (unsigned long long)row.borrow_rejected,
                    (unsigned long long)row.borrow_rejected_stale,
                    (unsigned long long)row.borrow_rejected_closing,
                    (unsigned long long)row.blocked_release,
                    (unsigned long long)row.deferred_released,
                    row.pending_releases, (unsigned long long)row.unleased_peek,
                    row.reserved_slots, (unsigned long long)row.registration_rejected);
        return s;
    }

    /// 整份快照的规范文本：首行总数，随后行按 kind 数值升序，每行以换行结束。
    inline AnsiString BuildResourceSnapshotCanonicalText(const ResourceTelemetryLedger::Snapshot &snap)
    {
        AnsiString out;
        hgl::Sprintf(out, "total_live=%llu stale=%llu wrap=%llu pending=%llu borrowed=%llu "
                          "pub_rej=%llu refresh=%llu publishers=%d breach=%u\n",
                     (unsigned long long)snap.total_live,
                     (unsigned long long)snap.total_stale_resolve,
                     (unsigned long long)snap.total_generation_wrap,
                     (unsigned long long)snap.total_pending_releases,
                     (unsigned long long)snap.total_borrowed_slots,
                     (unsigned long long)snap.publish_rejected,
                     (unsigned long long)snap.refresh_all_count,
                     snap.refreshable_publishers,
                     snap.breach_close);

        // 行序取决于发布者注册顺序，直接拼会随注册顺序漂移而无法作为回归基线，
        // 因此这里按 kind 数值升序重排（与冻结形式一致）。
        const int n = snap.rows.GetCount();

        for (int k = 0; k < kResourceBaselineKindLimit; ++k)
            for (int i = 0; i < n; ++i)
                if ((int)snap.rows[i].kind == k)
                {
                    out += BuildResourceSnapshotRowText(snap.rows[i]);
                    out += "\n";
                }

        return out;
    }

    // ── 画像段：回收链压力的聚合口径 ────────────────────────────────────────

    /**
     * 单行的「回收链压力」分数：只累加**瞬时**量。
     *
     * 两条刻意的排除（与 rh8-profile 的协议画像同一口径）：
     *   · 不按 live 排序 —— 用量大只说明忙，说明不了有没有卡住；
     *   · 不把 blocked_release / deferred_released 计入分数 —— 那是累计计数，
     *     计入后分数永不归零，已恢复正常的大类会永远挂在画像顶部。
     *     它们仍随行输出，作为诊断上下文。
     */
    inline uint64 ResourcePressureOf(const ResourceTelemetryLedger::Row &row)
    {
        return (uint64)row.pending_releases + (uint64)row.borrowed_slots;
    }

    /// 画像里的一条大类明细（字段与协议画像的行清单一致）。
    struct ResourcePressureRow
    {
        ResourceKind kind             = ResourceKind::Invalid;
        uint64       pressure         = 0;
        uint32       live             = 0;
        uint32       borrowed_slots   = 0;
        uint32       pending_releases = 0;
        uint64       blocked_release  = 0;
        uint64       deferred_released = 0;
        uint64       unleased_peek    = 0;
    };

    /**
     * 画像聚合结果。
     *
     * 行序刻意与协议文档不同：`resource.get_profile` 按压力降序**排名**（那是给人
     * 看的呈现），基线文本要的是**跨次可比对**，因此这里按 kind 升序输出，只收录
     * 压力非 0 的大类。两者用的是同一个冻结分数 ResourcePressureOf。
     */
    struct ResourcePressureProfile
    {
        ValueArray<ResourcePressureRow> kinds;          ///< kind 升序，只含压力非 0 的大类
        uint64                          pressure_total = 0;
    };

    inline ResourcePressureProfile BuildResourcePressureProfile(const ResourceTelemetryLedger::Snapshot &snap)
    {
        ResourcePressureProfile profile;
        const int n = snap.rows.GetCount();

        for (int k = 0; k < kResourceBaselineKindLimit; ++k)
            for (int i = 0; i < n; ++i)
            {
                const ResourceTelemetryLedger::Row &row = snap.rows[i];

                if ((int)row.kind != k)
                    continue;

                const uint64 pressure = ResourcePressureOf(row);

                if (pressure == 0)
                    continue;   // 没压力的不进画像：画像只回答「哪里卡着」

                ResourcePressureRow item;
                item.kind              = row.kind;
                item.pressure          = pressure;
                item.live              = row.live;
                item.borrowed_slots    = row.borrowed_slots;
                item.pending_releases  = row.pending_releases;
                item.blocked_release   = row.blocked_release;
                item.deferred_released = row.deferred_released;
                item.unleased_peek     = row.unleased_peek;

                profile.kinds.Add(item);
                profile.pressure_total += pressure;
            }

        return profile;
    }

    inline AnsiString BuildResourceProfileCanonicalText(const ResourcePressureProfile &profile)
    {
        AnsiString out;
        hgl::Sprintf(out, "pressure_total=%llu kinds=%u\n",
                     (unsigned long long)profile.pressure_total,
                     (uint32)profile.kinds.GetCount());

        for (int i = 0; i < profile.kinds.GetCount(); ++i)
        {
            const ResourcePressureRow &row = profile.kinds[i];
            AnsiString line;
            hgl::Sprintf(line, "kind=%d pressure=%llu live=%u borrowed=%u pending=%u "
                               "blocked=%llu deferred=%llu peek=%llu\n",
                         (int)row.kind, (unsigned long long)row.pressure,
                         row.live, row.borrowed_slots, row.pending_releases,
                         (unsigned long long)row.blocked_release,
                         (unsigned long long)row.deferred_released,
                         (unsigned long long)row.unleased_peek);
            out += line;
        }

        return out;
    }

    // ── 来源段：按大类聚合（§35.3）──────────────────────────────────────────

    /// 来源账本在一个大类上的聚合。
    struct ResourceSourceKindRow
    {
        ResourceKind kind         = ResourceKind::Invalid;
        uint32       sources      = 0;
        uint64       acquired     = 0;
        uint64       released     = 0;
        uint64       live         = 0;
        uint64       over_release = 0;
        uint64       rejected     = 0;
    };

    /**
     * 来源账本聚合。
     *
     * 刻意**不含来源名**：名字是调用方给的任意文本（只拒空），可能含空格或换行，
     * 放进按行比对的基线文本会让行边界不再稳定。来源身份在基线里由 kind 承担，
     * 逐来源明细（含名字）由协议文档 `resource.get_sources` 输出。
     *
     * `ledger_rejected` 与行内 `rejected` 是两个口径：前者是账本级拒绝
     * （非法 kind / 空名 / 未登记 id / count 0），后者是该来源上被拒的操作数。
     */
    struct ResourceSourceAggregate
    {
        ValueArray<ResourceSourceKindRow> kinds;              ///< kind 升序
        uint64 total_sources      = 0;
        uint64 total_live         = 0;
        uint64 total_over_release = 0;
        uint64 total_rejected     = 0;
        uint64 ledger_rejected    = 0;
        bool   has_live_leak      = false;
    };

    inline ResourceSourceAggregate BuildResourceSourceAggregate(const ResourceSourceLedger::Snapshot &snap,
                                                                uint64 ledger_rejected)
    {
        ResourceSourceAggregate agg;
        agg.total_sources      = snap.total_sources;
        agg.total_live         = snap.total_live;
        agg.total_over_release = snap.total_over_release;
        agg.ledger_rejected    = ledger_rejected;

        const int n = snap.rows.GetCount();

        for (int k = 0; k < kResourceBaselineKindLimit; ++k)
        {
            ResourceSourceKindRow item;
            item.kind = (ResourceKind)k;

            for (int i = 0; i < n; ++i)
            {
                const ResourceSourceLedger::Row &row = snap.rows[i];

                if ((int)row.kind != k)
                    continue;

                ++item.sources;
                item.acquired     += row.acquired;
                item.released     += row.released;
                item.live         += row.live;
                item.over_release += row.over_release;
                item.rejected     += row.rejected;
            }

            if (item.sources == 0)
                continue;

            agg.total_rejected += item.rejected;

            if (item.live > 0)
                agg.has_live_leak = true;

            agg.kinds.Add(item);
        }

        return agg;
    }

    inline AnsiString BuildResourceSourceCanonicalText(const ResourceSourceAggregate &agg)
    {
        AnsiString out;
        hgl::Sprintf(out, "total_sources=%llu live=%llu over_release=%llu rejected=%llu "
                          "ledger_rejected=%llu leak=%d\n",
                     (unsigned long long)agg.total_sources,
                     (unsigned long long)agg.total_live,
                     (unsigned long long)agg.total_over_release,
                     (unsigned long long)agg.total_rejected,
                     (unsigned long long)agg.ledger_rejected,
                     agg.has_live_leak ? 1 : 0);

        for (int i = 0; i < agg.kinds.GetCount(); ++i)
        {
            const ResourceSourceKindRow &row = agg.kinds[i];
            AnsiString line;
            hgl::Sprintf(line, "kind=%d sources=%u acq=%llu rel=%llu live=%llu over=%llu rej=%llu\n",
                         (int)row.kind, row.sources,
                         (unsigned long long)row.acquired, (unsigned long long)row.released,
                         (unsigned long long)row.live, (unsigned long long)row.over_release,
                         (unsigned long long)row.rejected);
            out += line;
        }

        return out;
    }

    // ── 基线文档：三段合成 ──────────────────────────────────────────────────

    /// 段名。比对时用来告诉调用方「差异落在哪一段」。
    static const char *const kResourceBaselineSnapshotSection = "[snapshot]";
    static const char *const kResourceBaselineProfileSection  = "[profile]";
    static const char *const kResourceBaselineSourceSection   = "[sources]";

    inline AnsiString BuildResourceTelemetryBaselineText(const ResourceTelemetryLedger::Snapshot &snap,
                                                         const ResourceSourceLedger::Snapshot &sources,
                                                         uint64 source_ledger_rejected)
    {
        AnsiString out;

        out += kResourceBaselineSnapshotSection;
        out += "\n";
        out += BuildResourceSnapshotCanonicalText(snap);

        out += kResourceBaselineProfileSection;
        out += "\n";
        out += BuildResourceProfileCanonicalText(BuildResourcePressureProfile(snap));

        out += kResourceBaselineSourceSection;
        out += "\n";
        out += BuildResourceSourceCanonicalText(BuildResourceSourceAggregate(sources, source_ledger_rejected));

        return out;
    }

    /// 取进程级两本账的当前快照合成基线文本（只读，不触发任何发布）。
    inline AnsiString BuildResourceTelemetryBaselineText()
    {
        const ResourceTelemetryLedger::Snapshot snap = GetResourceTelemetryLedger().GetSnapshot();
        ResourceSourceLedger &source_ledger = GetResourceSourceLedger();
        const ResourceSourceLedger::Snapshot sources = source_ledger.GetSnapshot();

        return BuildResourceTelemetryBaselineText(snap, sources, source_ledger.GetRejectedCount());
    }

    // ── 落盘与读回 ──────────────────────────────────────────────────────────

    /**
     * 把基线文本写盘。先写 `<path>.tmp` 再原子重命名，避免读到半截文件
     * （与 DebugCaptureQueue 的落盘范式一致）。目录不存在时自动创建。
     */
    inline bool WriteResourceTelemetryBaseline(const OSString &path, const AnsiString &text)
    {
        if (path.IsEmpty())
            return false;

        const OSString parent = filesystem::GetParentPath(path, false);

        if (!parent.IsEmpty() && !filesystem::MakePath(parent))
        {
            MLogError(ECSCore, u8"资源基线落盘失败：无法创建目录");
            return false;
        }

        const OSString tmp = path + OS_TEXT(".tmp");
        const int64    length = text.Length();

        // 流必须在重命名之前析构关闭，否则 Windows 上文件仍被占用。
        bool written = false;
        {
            io::OpenFileOutputStream stream(tmp, io::FileOpenMode::CreateTrunc);

            if (!stream)
            {
                MLogError(ECSCore, u8"资源基线落盘失败：无法创建临时文件");
                return false;
            }

            written = (length == 0) || (stream->Write(text.c_str(), length) == length);
        }

        if (!written)
        {
            MLogError(ECSCore, u8"资源基线落盘失败：写入不完整");
            filesystem::FileDelete(tmp);
            return false;
        }

        if (filesystem::FileExist(path))
            filesystem::FileDelete(path);

        if (!filesystem::FileRename(path, tmp))
        {
            MLogError(ECSCore, u8"资源基线落盘失败：重命名未成功");
            filesystem::FileDelete(tmp);
            return false;
        }

        return true;
    }

    /// 读回基线文本（整份读入，不做任何解析）。
    inline bool ReadResourceTelemetryBaseline(const OSString &path, AnsiString &out)
    {
        out.Clear();

        if (path.IsEmpty())
            return false;

        io::OpenFileInputStream stream(path);

        if (!stream)
            return false;

        const int64 size = stream->GetSize();

        if (size < 0)
            return false;

        if (size == 0)
            return true;

        ValueArray<char> buffer;

        if (!buffer.Resize((int)size + 1))
            return false;

        if (stream->Read(buffer.GetData(), size) != size)
            return false;

        buffer[(int)size] = 0;
        out = AnsiString(buffer.GetData(), (int)size);
        return true;
    }

    // ── 逐行比对：差异必须能定位到行 ────────────────────────────────────────

    /// 比对结果。`line` 是 1 起的行号；`same` 为真时其余字段无意义。
    struct ResourceBaselineDiff
    {
        bool       same           = true;
        int        line           = 0;        ///< 首个不同行的行号；行数不同时指向首个缺失行
        AnsiString section;                   ///< 该行所属段名
        AnsiString expected;
        AnsiString actual;
        int        expected_lines = 0;
        int        actual_lines   = 0;
    };

    /// 按换行拆成行（保留空行，行号才与文本一致）。
    inline void SplitResourceBaselineLines(const AnsiString &text, AnsiStringList &lines)
    {
        lines.Clear();

        const char *p   = text.c_str();
        const int   len = text.Length();
        int         start = 0;

        for (int i = 0; i < len; ++i)
            if (p[i] == '\n')
            {
                lines.Add(AnsiString(p + start, i - start));
                start = i + 1;
            }

        // 末尾没有换行时，最后一段仍是一行。
        if (start < len)
            lines.Add(AnsiString(p + start, len - start));
    }

    inline ResourceBaselineDiff CompareResourceTelemetryBaseline(const AnsiString &expected, const AnsiString &actual)
    {
        ResourceBaselineDiff diff;

        AnsiStringList left;
        AnsiStringList right;
        SplitResourceBaselineLines(expected, left);
        SplitResourceBaselineLines(actual, right);

        diff.expected_lines = left.GetCount();
        diff.actual_lines   = right.GetCount();

        const int common = diff.expected_lines < diff.actual_lines ? diff.expected_lines : diff.actual_lines;

        AnsiString section;

        for (int i = 0; i < common; ++i)
        {
            if (left[i] == kResourceBaselineSnapshotSection
                || left[i] == kResourceBaselineProfileSection
                || left[i] == kResourceBaselineSourceSection)
                section = left[i];

            if (!(left[i] == right[i]))
            {
                diff.same     = false;
                diff.line     = i + 1;
                diff.section  = section;
                diff.expected = left[i];
                diff.actual   = right[i];
                return diff;
            }
        }

        if (diff.expected_lines != diff.actual_lines)
        {
            diff.same    = false;
            diff.line    = common + 1;
            diff.section = section;

            if (common < diff.expected_lines)
                diff.expected = left[common];

            if (common < diff.actual_lines)
                diff.actual = right[common];
        }

        return diff;
    }
}//namespace hgl