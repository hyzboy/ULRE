#pragma once

/**
 * ResourceSourceLedger —— 资源**来源**账本。
 *
 * `ResourceTelemetryLedger` 回答「当前各资源大类有多少活着的槽位」，
 * 但它不回答另一个问题：**这些活着的资源是谁产出的**。
 * 一旦某个来源（资产解析、模板装配、材质编译、几何提交……）停止归还，
 * 汇总行只会显示「live 很高」，却没有名字可以追。
 *
 * 本账本为每个来源登记一条身份：`(ResourceKind, 来源名) → source_id`，
 * 并记录取用/归还次数与差值 `live`。它只做计数与聚合，不做判定、
 * 不持有任何资源载荷，也不参与生命周期决策。
 *
 * 关键口径：
 *
 *   · **登记幂等**：同 kind 同名重复登记返回同一个 source_id；
 *     不同 kind 即使同名也是不同来源。
 *   · **ID 永不复活**：source_id 单调分配，`Reset()` 之后已发出的 id 也绝不会
 *     指向新来源（`id_offset` 前移，旧 id 一律判为未登记）——否则一次 Reset
 *     就会把旧计数嫁接到一个毫不相干的来源上。
 *   · **live = acquired - released + over_release**（下限 0）：归还多于取用时
 *     差额累加进 `over_release`，`live` 停在 0 而不是负数；此后再次取用时，
 *     用这条公式才能还原真实未归还量 —— 单看 `acquired-released` 会得到负值。
 *   · **rejected**：非法 kind / 空来源名 / 未登记 id / count 0 的操作一律计数拒绝，
 *     保证账本自身不会被脏输入污染。
 *   · **行是 POD**：快照行按值拷贝（固定长度来源名），调用方拿到的快照
 *     与账本后续变化完全解耦，适合跨线程交给调试协议序列化。
 *
 * 线程契约：主线程写入（注册/取用/归还），调试侧只读快照（`GetSnapshot`）。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    class ResourceSourceLedger
    {
    public:

        static constexpr uint32 kInvalidSource = 0;
        static constexpr int    kNameCapacity  = 64;

        /// 快照行：纯 POD，可安全按值拷贝给调试侧
        struct Row
        {
            uint32       source_id      = kInvalidSource;
            ResourceKind kind           = ResourceKind::Invalid;
            char         name[kNameCapacity] = {};
            uint64       acquired       = 0;   ///< 从该来源取得资源的累计次数
            uint64       released       = 0;   ///< 归还到该来源的累计次数
            uint64       live           = 0;   ///< acquired - released（下限 0）
            uint64       over_release   = 0;   ///< 归还多于取用的累计次数（异常）
            uint64       rejected       = 0;   ///< 该来源上被拒的非法操作数
        };

        struct Snapshot
        {
            ValueArray<Row> rows;
            uint64 total_sources      = 0;
            uint64 total_live         = 0;
            uint64 total_over_release = 0;
        };

    private:

        struct Entry
        {
            Row  row;
            bool used = false;
        };

        ValueArray<Entry>              entries;       ///< index == source_id - id_offset - 1
        UnorderedMap<AnsiString,uint32> name_index;   ///< "kind:name" → source_id
        uint64                         rejected_total = 0;
        uint32                         id_offset      = 0;   ///< Reset 累计：已发出 id 永不复用

        static bool IsValidKind(const ResourceKind kind)
        {
            return kind != ResourceKind::Invalid
                && static_cast<int>(kind) < static_cast<int>(ResourceKind::Count);
        }

        Entry * FindEntry(const uint32 source_id)
        {
            if (source_id == kInvalidSource || source_id <= id_offset)
                return nullptr;

            const uint32 index = source_id - id_offset - 1;

            if (index >= static_cast<uint32>(entries.GetCount()))
                return nullptr;

            Entry &entry = entries[static_cast<int>(index)];

            return entry.used ? &entry : nullptr;
        }

        const Entry * FindEntry(const uint32 source_id) const
        {
            if (source_id == kInvalidSource || source_id <= id_offset)
                return nullptr;

            const uint32 index = source_id - id_offset - 1;

            if (index >= static_cast<uint32>(entries.GetCount()))
                return nullptr;

            const Entry &entry = entries[static_cast<int>(index)];

            return entry.used ? &entry : nullptr;
        }

    public:

        /// 登记来源（幂等）。非法 kind 或空名返回 kInvalidSource 并计入 rejected。
        uint32 RegisterSource(const ResourceKind kind, const AnsiString &name)
        {
            if (!IsValidKind(kind) || name.IsEmpty())
            {
                ++rejected_total;
                return kInvalidSource;
            }

            AnsiString key = AnsiString::numberOf(static_cast<int>(kind));
            key += ":";
            key += name;

            uint32 existing = kInvalidSource;

            if (name_index.TryGetValueByKey(key, existing))
                return existing;

            // id 空间用尽（Reset 太多次）：明确拒绝而不是回绕复用旧 id。
            if (id_offset >= 0xFFFFFFFFu - static_cast<uint32>(entries.GetCount()))
            {
                ++rejected_total;
                return kInvalidSource;
            }

            Entry * entry = entries.Add();
            if (!entry)
            {
                ++rejected_total;
                return kInvalidSource;
            }

            entry->used                    = true;
            entry->row.source_id           = id_offset + static_cast<uint32>(entries.GetCount());
            entry->row.kind                = kind;
            hgl::strcpy(entry->row.name, kNameCapacity, name);

            name_index.Add(key, entry->row.source_id);

            return entry->row.source_id;
        }

        /// 从该来源取得资源。未登记 id 或 count 0 计为拒绝。
        bool RecordAcquire(const uint32 source_id, const uint64 count = 1)
        {
            if (count == 0)
            {
                ++rejected_total;
                return false;
            }

            Entry * entry = FindEntry(source_id);

            if (!entry)
            {
                ++rejected_total;
                return false;
            }

            entry->row.acquired += count;
            entry->row.live     += count;

            return true;
        }

        /// 归还到该来源。未登记 id 或 count 0 计为拒绝；归还多于取用时累加 over_release。
        bool RecordRelease(const uint32 source_id, const uint64 count = 1)
        {
            if (count == 0)
            {
                ++rejected_total;
                return false;
            }

            Entry * entry = FindEntry(source_id);

            if (!entry)
            {
                ++rejected_total;
                return false;
            }

            entry->row.released += count;

            if (count > entry->row.live)
            {
                entry->row.over_release += count - entry->row.live;
                entry->row.live          = 0;
            }
            else
            {
                entry->row.live -= count;
            }

            return true;
        }

        bool Has(const uint32 source_id) const
        {
            return FindEntry(source_id) != nullptr;
        }

        /// 取某来源当前行（未登记返回空白行）
        Row Get(const uint32 source_id) const
        {
            const Entry * entry = FindEntry(source_id);

            return entry ? entry->row : Row();
        }

        /// 全量快照（调试/协议侧使用）
        Snapshot GetSnapshot() const
        {
            Snapshot snapshot;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const Entry &entry = entries[i];

                if (!entry.used)
                    continue;

                snapshot.rows.Add(entry.row);
                ++snapshot.total_sources;
                snapshot.total_live         += entry.row.live;
                snapshot.total_over_release += entry.row.over_release;
            }

            return snapshot;
        }

        /// 按资源大类过滤的快照
        Snapshot GetByKind(const ResourceKind kind) const
        {
            Snapshot snapshot;

            if (!IsValidKind(kind))
                return snapshot;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const Entry &entry = entries[i];

                if (!entry.used || entry.row.kind != kind)
                    continue;

                snapshot.rows.Add(entry.row);
                ++snapshot.total_sources;
                snapshot.total_live         += entry.row.live;
                snapshot.total_over_release += entry.row.over_release;
            }

            return snapshot;
        }

        /// 是否有任何来源仍有未归还资源（泄漏候选，非判定）
        bool HasLiveLeak() const
        {
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const Entry &entry = entries[i];

                if (entry.used && entry.row.live != 0)
                    return true;
            }

            return false;
        }

        uint64 GetRejectedCount() const { return rejected_total; }

        void Reset()
        {
            // 已发出的 id 必须全部作废且永不复用：把 id_offset 前移到本段末尾。
            id_offset     += static_cast<uint32>(entries.GetCount());
            entries.Clear();
            name_index.Clear();
            rejected_total = 0;
        }
    };

    /// 进程级来源账本（注册表在帧边界推送；调试侧只读快照）
    inline ResourceSourceLedger &GetResourceSourceLedger()
    {
        static ResourceSourceLedger ledger;
        return ledger;
    }
}//namespace hgl
