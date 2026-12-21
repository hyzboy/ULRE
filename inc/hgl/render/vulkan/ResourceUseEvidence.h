#pragma once

/**
 * ResourceUseEvidence —— 跨队列使用证据的汇合（阶段 B04）。
 *
 * 解决的问题：一个资源可能被多条队列（渲染 / compute / 上传 / 回读）使用，
 * 而单条 `GpuSubmissionToken` 只证明**一次提交**。用最后一条渲染 token 代替全部
 * 使用会提前释放仍被其它队列引用的载荷；把不同队列的水位互相比较则会得出错误
 * 结论。本类把「这一资源相关的全部提交」收敛成一组证据：
 *
 *   Empty    没有任何已受理提交（CPU-only 资源不得伪造凭据）
 *   Pending  至少一条尚未证明完成
 *   Complete 每一条都已证明完成 ⇒ 才允许物理回收
 *   Unknown  任一不可判定（设备丢失 / 追踪器不可用 / 记录冲刷 / 代际混乱）
 *
 * 纪律：
 *   · 只有 `Complete` 允许释放；`Unknown` 与 `Pending` 一样保留载荷，并分开计数；
 *   · token 必须是提交成功瞬间保存的不可变值，本类**不组装** token、不重查队列；
 *   · 不同 `device_generation` 的 token 不能合并成一次证明（设备已重建）；
 *   · 同一 (queue_instance, device_generation, submit_serial) 幂等去重；
 *   · 容量满 ⇒ `Add` 返回 false 且不改变任何状态（不可静默丢弃证据）。
 *
 * 本类不做 GPU 等待、不读回、不推进帧；`Query` 只调用给定的完成 oracle。
 * 因此它可以在无后续帧的关闭循环中被反复查询，由调用方决定何时放弃（结果必须是
 * Blocked / Unknown，而不是假成功）。
 *
 * 线程契约：拥有者线程（与退休环一致）。
 * 严禁 STL。
 */

#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /// 证据汇合结论。
    enum class UseEvidenceState : uint8
    {
        Empty = 0,
        Pending,
        Complete,
        Unknown,
    };

    inline const char * GetUseEvidenceStateName(const UseEvidenceState state) noexcept
    {
        switch (state)
        {
            case UseEvidenceState::Empty:    return "Empty";
            case UseEvidenceState::Pending:  return "Pending";
            case UseEvidenceState::Complete: return "Complete";
            case UseEvidenceState::Unknown:  return "Unknown";
        }
        return "Unknown";
    }

    class ResourceUseEvidence
    {
    public:

        static constexpr uint32 kDefaultCapacity = 8;

        struct Stats
        {
            uint32 active           = 0;   ///< 当前保留的证据条数
            uint32 capacity         = 0;
            uint64 added            = 0;
            uint64 deduplicated     = 0;
            uint64 rejected_invalid = 0;
            uint64 rejected_capacity= 0;
            uint64 removed          = 0;
            uint64 unknown_queries  = 0;   ///< 最近一次 Query 中判为 Unknown 的证据数
            uint64 pending_queries  = 0;   ///< 最近一次 Query 中判为 Pending 的证据数
        };

        struct Entry
        {
            GpuSubmissionToken token;
        };

    private:

        ValueArray<Entry> entries;
        uint32 capacity_limit = kDefaultCapacity;
        mutable Stats stats;

        int Find(const GpuSubmissionToken &token) const noexcept
        {
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const GpuSubmissionToken &item = entries[i].token;

                if (item.queue_instance    == token.queue_instance &&
                    item.device_generation == token.device_generation &&
                    item.submit_serial     == token.submit_serial)
                    return i;
            }

            return -1;
        }

    public:

        ResourceUseEvidence() = default;

        explicit ResourceUseEvidence(const uint32 capacity)
            : capacity_limit(capacity == 0 ? kDefaultCapacity : capacity) {}

        ResourceUseEvidence(const ResourceUseEvidence &) = delete;
        ResourceUseEvidence &operator=(const ResourceUseEvidence &) = delete;

        /**
         * 记录一次提交。
         *
         * @return true = 已记录或已存在（幂等）；false = 无效 token / 容量不足，
         *         两种情况下集合与已有证据都不改变。
         */
        bool Add(const GpuSubmissionToken &token)
        {
            if (!token.IsValid())
            {
                ++stats.rejected_invalid;
                return false;
            }

            if (Find(token) >= 0)
            {
                ++stats.deduplicated;
                return true;
            }

            if (static_cast<uint32>(entries.GetCount()) >= capacity_limit)
            {
                ++stats.rejected_capacity;
                return false;
            }

            try
            {
                entries.Reserve(entries.GetCount() + 1);
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return false;
            }

            Entry entry;
            entry.token = token;

            try
            {
                entries.Add(entry);
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return false;
            }

            ++stats.added;
            return true;
        }

        /// 仅在 oracle 证明该条提交完成后摘除，Pending/Unknown 必须保留。
        bool Remove(const GpuSubmissionToken &token, const SubmissionCompletionOracle &oracle)
        {
            const int index = Find(token);

            if (index < 0)
                return false;

            if (oracle.Query(entries[index].token) != SubmissionCompletion::Complete)
                return false;

            entries.Delete(index, 1);
            ++stats.removed;
            return true;
        }

        bool Has(const GpuSubmissionToken &token) const noexcept { return Find(token) >= 0; }

        uint32 Count() const noexcept { return static_cast<uint32>(entries.GetCount()); }

        /// 仅在全部证据已证明完成或集合为空时清空。
        bool Clear(const SubmissionCompletionOracle &oracle)
        {
            const UseEvidenceState state = Query(oracle);
            if (state != UseEvidenceState::Complete && state != UseEvidenceState::Empty)
                return false;

            stats.removed += static_cast<uint32>(entries.GetCount());
            entries.Clear();
            return true;
        }

        /**
         * 汇合当前全部证据。
         *
         * 顺序即优先级：空 ⇒ Empty；任一代际不一致或 oracle 判 Unknown ⇒ Unknown；
         * 任一 Pending ⇒ Pending；全部 Complete ⇒ Complete。
         */
        UseEvidenceState Query(const SubmissionCompletionOracle &oracle) const
        {
            stats.unknown_queries = 0;
            stats.pending_queries = 0;

            if (entries.IsEmpty())
                return UseEvidenceState::Empty;

            const uint64 device_generation = entries[0].token.device_generation;
            bool all_complete = true;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                const GpuSubmissionToken &token = entries[i].token;

                // 跨设备代际的 token 无法合并成同一次完成证明。
                if (token.device_generation != device_generation)
                {
                    ++stats.unknown_queries;
                    return UseEvidenceState::Unknown;
                }

                switch (oracle.Query(token))
                {
                    case SubmissionCompletion::Complete:
                        break;

                    case SubmissionCompletion::Pending:
                        ++stats.pending_queries;
                        all_complete = false;
                        break;

                    case SubmissionCompletion::Unknown:
                        ++stats.unknown_queries;
                        return UseEvidenceState::Unknown;
                }
            }

            return all_complete ? UseEvidenceState::Complete : UseEvidenceState::Pending;
        }

        /// 仅当全部已证明完成时才移除这些证据；返回移除条数（Unknown/Pending 一条不动）。
        uint32 PruneProven(const SubmissionCompletionOracle &oracle)
        {
            if (Query(oracle) != UseEvidenceState::Complete)
                return 0;

            const uint32 count = static_cast<uint32>(entries.GetCount());
            entries.Clear();
            stats.removed += count;
            return count;
        }

        /// 诊断列举（只读，不查询 oracle）。
        template<typename Visitor>
        void Visit(Visitor &&fn) const noexcept
        {
            for (int i = 0; i < entries.GetCount(); ++i)
                fn(entries[i].token);
        }

        Stats GetStats() const noexcept
        {
            Stats snapshot = stats;
            snapshot.active   = static_cast<uint32>(entries.GetCount());
            snapshot.capacity = capacity_limit;
            return snapshot;
        }

        bool SetCapacityLimitForTesting(const uint32 limit) noexcept
        {
            if (limit < static_cast<uint32>(entries.GetCount()))
                return false;

            capacity_limit = limit;
            return true;
        }
    };//class ResourceUseEvidence
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
