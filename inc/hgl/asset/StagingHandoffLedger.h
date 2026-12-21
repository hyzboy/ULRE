#pragma once

/**
 * StagingHandoffLedger —— 传输 staging 的阶段账本（阶段 B05）。
 *
 * 存在的问题：文件 IO 线程可以直接写映射 staging；回调派发、上传作业接管和
 * GPU 使用发生在不同时机。只统计「分配了几个缓冲」无法回答最关键的问题：
 *
 *   这个 staging 现在还能不能被回收？
 *
 * 本类把每个 staging 的**唯一阶段**显式记录，并把「IO 可能仍在写」与「所有权已
 * 交给上传/GPU」分别表达：
 *
 *   IoWriting ──IoDone──▶ CallbackDispatched ──HandOff──▶ UploadOwned
 *       │                        │                           │
 *       │Cancel                  │Cancel                     ├─Submit──▶ GpuInFlight
 *       ▼                        ▼                           │              │
 *   CancelPending ──IoDone──▶ Cancelled                   Cancel           Complete
 *   （仍不可回收）                                            ▼              ▼
 *                                                        Cancelled       Released
 *
 * 硬规则：
 *   · `CanReclaim` 只在 `CallbackDispatched / Cancelled / Released` 为真；
 *     `IoWriting` 与 `CancelPending` 期间 IO 线程仍可能写内存，**不得回收**；
 *   · `GpuInFlight` 期间不得 `Cancel`，只能用提交凭据和完成预言机确认完成；
 *   · 终态 `Released / Cancelled` 幂等拒绝重复迁移，不静默覆盖；
 *   · 容量不足时 `Begin` 失败且不改变任何条目；
 *   · 同一账本的受理编号必须严格递增，压缩终态后也不得复用旧编号；
 *   · `LeakCount/LeakBytes` 只统计未到终态的条目，供关闭报告如实使用。
 *
 * 本类只是账本：不分配 buffer、不映射、不等待 IO 或 GPU。GPU 路径仅适用于
 * 调用方已证明该 staging 的全部 GPU 使用属于同一次提交的情形；多次提交、
 * 未决录制或其他用途必须另行汇合证据，不能仅凭本账本回收。
 *
 * 线程契约：主线程（回调派发与上传接管线程）。IO 线程不得直接推进本账本。
 *
 * 严禁 STL。
 */

#include <hgl/type/ValueArray.h>
#include <hgl/CoreType.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::asset
{
    /// staging 的阶段。
    enum class StagingPhase : uint8
    {
        Invalid = 0,
        IoWriting,          ///< IO 线程可能仍在写：不可回收
        CancelPending,      ///< 已请求取消，但 IO 尚未确认结束：不可回收
        CallbackDispatched, ///< IO 已结束，回调已派发；handler 可回收或移交
        UploadOwned,        ///< 所有权已交给上传作业：IO/handler 不得回收
        GpuInFlight,        ///< 已提交 GPU：必须等完成证据
        Released,           ///< 终态：正常回收完成
        Cancelled,          ///< 终态：取消后回收完成
    };

    inline const char * GetStagingPhaseName(const StagingPhase phase) noexcept
    {
        switch (phase)
        {
            case StagingPhase::Invalid:            return "Invalid";
            case StagingPhase::IoWriting:          return "IoWriting";
            case StagingPhase::CancelPending:      return "CancelPending";
            case StagingPhase::CallbackDispatched: return "CallbackDispatched";
            case StagingPhase::UploadOwned:        return "UploadOwned";
            case StagingPhase::GpuInFlight:        return "GpuInFlight";
            case StagingPhase::Released:           return "Released";
            case StagingPhase::Cancelled:          return "Cancelled";
        }
        return "Unknown";
    }

    /// 迁移结论。
    enum class StagingHandoffResult : uint8
    {
        Ok = 0,
        UnknownId,        ///< 未登记的请求号
        DuplicateId,      ///< Begin 时请求号已存在
        StaleId,          ///< 编号不大于最后受理的编号
        Capacity,         ///< 容量不足（未改变状态）
        Illegal,          ///< 当前阶段不允许该迁移（未改变状态）
        AlreadyTerminal,  ///< 已 Released/Cancelled：重复完成/取消
        InvalidSubmission,///< 无有效提交凭据
        GpuPending,       ///< 提交尚未完成
        GpuUnknown,       ///< 无法证明提交完成
    };

    inline const char * GetStagingHandoffResultName(const StagingHandoffResult result) noexcept
    {
        switch (result)
        {
            case StagingHandoffResult::Ok:              return "Ok";
            case StagingHandoffResult::UnknownId:       return "UnknownId";
            case StagingHandoffResult::DuplicateId:     return "DuplicateId";
            case StagingHandoffResult::StaleId:         return "StaleId";
            case StagingHandoffResult::Capacity:        return "Capacity";
            case StagingHandoffResult::Illegal:         return "Illegal";
            case StagingHandoffResult::AlreadyTerminal: return "AlreadyTerminal";
            case StagingHandoffResult::InvalidSubmission: return "InvalidSubmission";
            case StagingHandoffResult::GpuPending:      return "GpuPending";
            case StagingHandoffResult::GpuUnknown:      return "GpuUnknown";
        }
        return "Unknown";
    }

    class StagingHandoffLedger
    {
    public:

        static constexpr uint32 kDefaultCapacity = 256;

        struct Stats
        {
            uint32 active        = 0;   ///< 未到终态的条目数
            uint32 slot_count    = 0;
            uint64 peak_bytes    = 0;
            uint64 begun         = 0;
            uint64 io_done       = 0;
            uint64 handoffs      = 0;
            uint64 submitted     = 0;
            uint64 completed     = 0;
            uint64 cancelled     = 0;
            uint64 rejected_capacity = 0;
            uint64 rejected_duplicate = 0;
            uint64 rejected_stale_id = 0;
            uint64 rejected_illegal    = 0;
            uint64 rejected_terminal   = 0;
            uint64 compacted     = 0;
        };

        struct Entry
        {
            uint64        id    = 0;
            uint64        bytes = 0;
            StagingPhase  phase = StagingPhase::Invalid;
            ::hgl::render::vulkan::GpuSubmissionToken submission;
        };

    private:

        ValueArray<Entry> entries;
        uint32 capacity_limit = kDefaultCapacity;
        uint64 last_accepted_id = 0;
        mutable Stats stats;

        int Find(const uint64 id) const noexcept
        {
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (entries[i].id == id)
                    return i;
            }

            return -1;
        }

        StagingHandoffResult Move(const uint64 id, const StagingPhase from_a,
                                  const StagingPhase from_b, const StagingPhase to)
        {
            const int index = Find(id);

            if (index < 0)
                return StagingHandoffResult::UnknownId;

            Entry &entry = entries[index];

            if (entry.phase == StagingPhase::Released || entry.phase == StagingPhase::Cancelled)
            {
                ++stats.rejected_terminal;
                return StagingHandoffResult::AlreadyTerminal;
            }

            if (entry.phase != from_a && entry.phase != from_b)
            {
                ++stats.rejected_illegal;
                return StagingHandoffResult::Illegal;
            }

            entry.phase = to;
            return StagingHandoffResult::Ok;
        }

        static bool IsTerminal(const StagingPhase phase) noexcept
        {
            return phase == StagingPhase::Released || phase == StagingPhase::Cancelled;
        }

    public:

        StagingHandoffLedger() = default;

        explicit StagingHandoffLedger(const uint32 capacity)
            : capacity_limit(capacity == 0 ? kDefaultCapacity : capacity) {}

        /// 登记一个即将由 IO 写入的 staging。
        StagingHandoffResult Begin(const uint64 id, const uint64 bytes)
        {
            if (id == 0)
                return StagingHandoffResult::UnknownId;

            if (Find(id) >= 0)
            {
                ++stats.rejected_duplicate;
                return StagingHandoffResult::DuplicateId;
            }

            if (id <= last_accepted_id)
            {
                ++stats.rejected_stale_id;
                return StagingHandoffResult::StaleId;
            }

            if (static_cast<uint32>(entries.GetCount()) >= capacity_limit)
            {
                ++stats.rejected_capacity;
                return StagingHandoffResult::Capacity;
            }

            try
            {
                entries.Reserve(entries.GetCount() + 1);
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return StagingHandoffResult::Capacity;
            }

            Entry entry;
            entry.id    = id;
            entry.bytes = bytes;
            entry.phase = StagingPhase::IoWriting;

            try
            {
                if (entries.Add(entry) < 0)
                {
                    ++stats.rejected_capacity;
                    return StagingHandoffResult::Capacity;
                }
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return StagingHandoffResult::Capacity;
            }

            last_accepted_id = id;
            ++stats.begun;

            if (bytes > stats.peak_bytes)
                stats.peak_bytes = bytes;

            return StagingHandoffResult::Ok;
        }

        /// IO 已结束（回调到达或取消已确认）；`CancelPending` 直接转 `Cancelled`。
        StagingHandoffResult IoDone(const uint64 id)
        {
            const int index = Find(id);

            if (index < 0)
                return StagingHandoffResult::UnknownId;

            Entry &entry = entries[index];

            if (IsTerminal(entry.phase))
            {
                ++stats.rejected_terminal;
                return StagingHandoffResult::AlreadyTerminal;
            }

            // 取消已请求：IO 确认后直接进入终态，不再派发上传。
            if (entry.phase == StagingPhase::CancelPending)
            {
                entry.phase = StagingPhase::Cancelled;
                ++stats.io_done;
                ++stats.cancelled;
                return StagingHandoffResult::Ok;
            }

            if (entry.phase != StagingPhase::IoWriting)
            {
                ++stats.rejected_illegal;
                return StagingHandoffResult::Illegal;
            }

            entry.phase = StagingPhase::CallbackDispatched;
            ++stats.io_done;
            return StagingHandoffResult::Ok;
        }

        /// 回调把 staging 移交给上传作业（或异步装载器）。
        StagingHandoffResult HandOff(const uint64 id)
        {
            const StagingHandoffResult result =
                Move(id, StagingPhase::CallbackDispatched, StagingPhase::CallbackDispatched,
                     StagingPhase::UploadOwned);

            if (result == StagingHandoffResult::Ok)
                ++stats.handoffs;

            return result;
        }

        /// 唯一 GPU 使用已提交；凭据必须来自实际成功的提交。
        StagingHandoffResult Submit(const uint64 id, const ::hgl::render::vulkan::GpuSubmissionToken &submission)
        {
            if (!submission.IsValid())
                return StagingHandoffResult::InvalidSubmission;

            const StagingHandoffResult result =
                Move(id, StagingPhase::UploadOwned, StagingPhase::UploadOwned,
                     StagingPhase::GpuInFlight);

            if (result == StagingHandoffResult::Ok)
            {
                entries[Find(id)].submission = submission;
                ++stats.submitted;
            }

            return result;
        }

        /// 未提交 GPU 使用的同步回收完成。
        StagingHandoffResult Complete(const uint64 id)
        {
            const StagingHandoffResult result =
                Move(id, StagingPhase::UploadOwned, StagingPhase::UploadOwned,
                     StagingPhase::Released);

            if (result == StagingHandoffResult::Ok)
                ++stats.completed;

            return result;
        }

        /// 根据绑定的提交凭据确认 GPU 完成；Pending/Unknown 不改变状态。
        StagingHandoffResult CompleteGpu(const uint64 id, const ::hgl::render::vulkan::SubmissionCompletionOracle &oracle)
        {
            const int index = Find(id);

            if (index < 0)
                return StagingHandoffResult::UnknownId;

            Entry &entry = entries[index];

            if (IsTerminal(entry.phase))
            {
                ++stats.rejected_terminal;
                return StagingHandoffResult::AlreadyTerminal;
            }

            if (entry.phase != StagingPhase::GpuInFlight)
            {
                ++stats.rejected_illegal;
                return StagingHandoffResult::Illegal;
            }

            switch (oracle.Query(entry.submission))
            {
                case ::hgl::render::vulkan::SubmissionCompletion::Pending: return StagingHandoffResult::GpuPending;
                case ::hgl::render::vulkan::SubmissionCompletion::Unknown: return StagingHandoffResult::GpuUnknown;
                case ::hgl::render::vulkan::SubmissionCompletion::Complete:
                    entry.phase = StagingPhase::Released;
                    ++stats.completed;
                    return StagingHandoffResult::Ok;
            }

            return StagingHandoffResult::GpuUnknown;
        }

        /**
         * 请求取消或取消后回收。
         *
         * `IoWriting → CancelPending`（仍不可回收，重复取消幂等）；
         * `CallbackDispatched → Cancelled`；`UploadOwned` 与 `GpuInFlight` 一律
         * `Illegal`：所有权已交给上传作业 / 提交在飞，handler 不得单方面回收。
         */
        StagingHandoffResult Cancel(const uint64 id)
        {
            const int index = Find(id);

            if (index < 0)
                return StagingHandoffResult::UnknownId;

            Entry &entry = entries[index];

            if (IsTerminal(entry.phase))
            {
                ++stats.rejected_terminal;
                return StagingHandoffResult::AlreadyTerminal;
            }

            if (entry.phase == StagingPhase::CancelPending)
                return StagingHandoffResult::Ok;

            if (entry.phase == StagingPhase::IoWriting)
            {
                entry.phase = StagingPhase::CancelPending;
                return StagingHandoffResult::Ok;
            }

            if (entry.phase != StagingPhase::CallbackDispatched)
            {
                ++stats.rejected_illegal;
                return StagingHandoffResult::Illegal;
            }

            entry.phase = StagingPhase::Cancelled;
            ++stats.cancelled;
            return StagingHandoffResult::Ok;
        }

        /**
         * 该 staging 现在能否被回收。
         *
         * 只有 IO 已结束且所有权未被上传/GPU 持有时才为真。未知 id 一律 false。
         */
        bool CanReclaim(const uint64 id) const noexcept
        {
            const int index = Find(id);

            if (index < 0)
                return false;

            switch (entries[index].phase)
            {
                case StagingPhase::CallbackDispatched:
                case StagingPhase::Released:
                case StagingPhase::Cancelled:
                    return true;

                default:
                    return false;
            }
        }

        StagingPhase PhaseOf(const uint64 id) const noexcept
        {
            const int index = Find(id);
            return index < 0 ? StagingPhase::Invalid : entries[index].phase;
        }

        /// 未到终态的条目数（关闭报告用）。
        uint32 LeakCount() const noexcept
        {
            uint32 count = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (!IsTerminal(entries[i].phase))
                    ++count;
            }

            return count;
        }

        uint64 LeakBytes() const noexcept
        {
            uint64 bytes = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (!IsTerminal(entries[i].phase))
                    bytes += entries[i].bytes;
            }

            return bytes;
        }

        uint64 BytesInPhase(const StagingPhase phase) const noexcept
        {
            uint64 bytes = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (entries[i].phase == phase)
                    bytes += entries[i].bytes;
            }

            return bytes;
        }

        /// 移除已终态条目（调用方已确认回收），返回移除数。
        uint32 CompactTerminal() noexcept
        {
            uint32 removed = 0;

            for (int i = entries.GetCount() - 1; i >= 0; --i)
            {
                if (!IsTerminal(entries[i].phase))
                    continue;

                entries.Delete(i, 1);
                ++removed;
            }

            stats.compacted += removed;
            return removed;
        }

        template<typename Visitor>
        void Visit(Visitor &&fn) const noexcept
        {
            for (int i = 0; i < entries.GetCount(); ++i)
                fn(entries[i]);
        }

        Stats GetStats() const noexcept
        {
            Stats snapshot = stats;
            snapshot.slot_count = static_cast<uint32>(entries.GetCount());
            snapshot.active     = LeakCount();
            return snapshot;
        }

        bool SetCapacityLimitForTesting(const uint32 limit) noexcept
        {
            if (limit < static_cast<uint32>(entries.GetCount()))
                return false;

            capacity_limit = limit;
            return true;
        }
    };//class StagingHandoffLedger
}//namespace hgl::asset
