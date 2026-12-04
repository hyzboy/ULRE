#pragma once

/**
 * ResourceTelemetryLedger —— 全局资源健康账本。
 *
 * 只做汇总，不做判定：各注册表把自己的 `GenerationalSlotMap::Stats` 推上来，
 * 本账本给出**按资源大类**的活跃数、峰值、容量、分配/释放总数，以及最关键的
 * 两项「安全指标」：
 *
 *   · stale_resolve（代际失配拦截次数）—— 每一次都代表「有一个持有者拿着已失效
 *     的句柄来解析」。正常运行时应当恒为 0；非 0 说明代码里有跨生命周期持有。
 *   · generation_wrap（槽位代际回绕次数）—— 20 位代际回绕后，理论上极旧的句柄
 *     可能重新命中。非 0 说明该槽位复用次数已达百万级，必须提高警惕。
 *
 * 为什么把这两项单独拎出来：句柄化之后，"读到了别人的对象"这种事故不再表现为
 * 崩溃或错画，而是表现为这个计数上涨。把它做成全局可见量，才能让
 * `DebugBridge` / `ulre-render` 主动发现而不是等美术说"模型不对"。
 *
 * 线程契约：主线程写入（帧边界），调试侧读取时取快照（`GetSnapshot`）。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    class ResourceTelemetryLedger
    {
    public:

        struct Row
        {
            ResourceKind kind        = ResourceKind::Invalid;
            uint32 live              = 0;   ///< 当前存活
            uint32 peak              = 0;   ///< 历史峰值
            uint32 capacity          = 0;   ///< 槽位容量
            uint64 total_acquired    = 0;
            uint64 total_released    = 0;
            uint64 stale_resolve     = 0;   ///< 代际失配拦截（安全指标）
            uint64 generation_wrap   = 0;   ///< 代际回绕（安全指标）
            uint64 rejected          = 0;   ///< 非法参数被拒
            uint64 estimated_bytes   = 0;   ///< 估算占用（live × 每条字节数；0 = 未提供）
        };

        struct Snapshot
        {
            ValueArray<Row> rows;
            uint64 total_live          = 0;
            uint64 total_stale_resolve = 0;
            uint64 total_generation_wrap = 0;
        };

    private:

        struct Entry
        {
            Row  row;
            bool used = false;
        };

        Entry entries[static_cast<int>(ResourceKind::Count)];

    public:

        /**
         * 用一张代际槽表的统计刷新某资源大类。
         *
         * `bytes_per_slot` 非 0 时同时更新估算占用（live × bytes）。
         * 峰值只在变高时刷新 —— 它回答的是「历史上同时有多少」，不是当前值。
         */
        template<typename Tag, typename Payload>
        void Publish(const GenerationalSlotMap<Tag, Payload> &slots,
                     const uint64 bytes_per_slot = 0)
        {
            const auto stats = slots.GetStats();

            const int index = static_cast<int>(ResourceKindOf<Tag>::value);
            if (index <= 0 || index >= static_cast<int>(ResourceKind::Count))
                return;

            Entry &entry = entries[index];
            entry.used = true;

            entry.row.kind            = ResourceKindOf<Tag>::value;
            entry.row.live            = stats.live_count;
            entry.row.capacity        = stats.slot_count;
            entry.row.total_acquired  = stats.total_acquired;
            entry.row.total_released  = stats.total_released;
            entry.row.stale_resolve   = stats.stale_resolve_count;
            entry.row.generation_wrap = stats.generation_wrap_count;
            entry.row.rejected        = stats.reject_count;
            entry.row.estimated_bytes = bytes_per_slot
                ? static_cast<uint64>(stats.live_count) * bytes_per_slot
                : 0;

            if (stats.live_count > entry.row.peak)
                entry.row.peak = stats.live_count;
        }

        /// 取某大类的当前行（未发布过则返回空白行）
        Row Get(const ResourceKind kind) const
        {
            const int index = static_cast<int>(kind);
            if (index <= 0 || index >= static_cast<int>(ResourceKind::Count))
                return Row();

            return entries[index].used ? entries[index].row : Row();
        }

        /// 取全量快照（调试/协议侧使用）
        Snapshot GetSnapshot() const
        {
            Snapshot snapshot;

            for (int i = 1; i < static_cast<int>(ResourceKind::Count); ++i)
            {
                if (!entries[i].used)
                    continue;

                snapshot.rows.Add(entries[i].row);
                snapshot.total_live += entries[i].row.live;
                snapshot.total_stale_resolve += entries[i].row.stale_resolve;
                snapshot.total_generation_wrap += entries[i].row.generation_wrap;
            }

            return snapshot;
        }

        /// 是否有任何一类报告过「代际失配拦截」。健康检查的一票否决项。
        bool HasStaleResolve() const
        {
            for (int i = 1; i < static_cast<int>(ResourceKind::Count); ++i)
                if (entries[i].used && entries[i].row.stale_resolve != 0)
                    return true;

            return false;
        }

        void Reset()
        {
            for (int i = 0; i < static_cast<int>(ResourceKind::Count); ++i)
                entries[i] = Entry();
        }
    };

    /// 进程级账本（注册表在帧边界推送；调试侧只读快照）
    inline ResourceTelemetryLedger &GetResourceTelemetryLedger()
    {
        static ResourceTelemetryLedger ledger;
        return ledger;
    }
}//namespace hgl
