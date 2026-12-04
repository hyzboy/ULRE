#pragma once

/**
 * ResourceReleaseContext —— 稳定释放上下文、有界释放任务与异步请求版本
 * （rh2-release-context）。
 *
 * 需要同时成立的四件事：
 *
 *   1. **身份稳定**：回调目标与来源身份不得使用裸 `this`。同一地址重建的
 *      两个上下文必须被区分，否则迟到的回调会写进新对象（R0 审计缺陷）。
 *   2. **寿命受保护**：上下文销毁后，迟到的结果必须被拒绝，而不是解引用
 *      已释放的对象。迟到的结果只凭 ID 查目录，不接触已析构对象。
 *   3. **有界任务**：释放任务容量有限；预留失败不得消耗资源所有权。
 *   4. **取消不等于完成**：`Cancelled` / `Lost` 与 `Completed` 严格区分，
 *      取消票据永远不能被当作 GPU 完成证据。
 *
 * 本类型**不**持有 `Payload*`：它只管理「请求身份与状态」。载荷所有权由
 * `ManagedResource` 等拥有者负责；容量拒绝时拥有权原样保留。
 *
 * 线程契约：状态修改在拥有者线程；目录查找可从任意线程（短自旋锁 + 强引用）。
 */

#include <hgl/CoreType.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/Smart.h>
#include <hgl/sync/Atomic.h>

namespace hgl
{
    /// 释放请求的状态。`Cancelled`/`Lost` 都不是完成证明。
    enum class ReleaseRequestState : uint8
    {
        Free = 0,       ///< 空槽位
        Reserved,       ///< 已预留，尚未提交
        Submitted,      ///< 已提交，等待完成证据
        Completed,      ///< 已证明完成（只由 AcceptResult 置位）
        Cancelled,      ///< 已取消：**不是**完成
        Lost,           ///< 设备丢失/无法证明：**不是**完成
    };

    /// 一次释放请求的票据：只含身份，不含资源指针。
    struct ReleaseTicket
    {
        uint64 context_id = 0;   ///< 发出请求的上下文（稳定 ID，不是地址）
        uint64 request_id = 0;   ///< 请求序（上下文内单调递增）
        uint32 slot       = 0;   ///< 内部槽位
        uint32 generation = 0;   ///< 槽位代际（防止旧票据命中复用槽）

        bool IsValid() const noexcept { return context_id != 0 && request_id != 0; }
    };

    /// 结果的结论：接受、重复、或可归因的拒绝。
    enum class ReleaseResultCode : uint8
    {
        Accepted = 0,
        DuplicateResult,       ///< 已完成：不得再次回写
        RejectedCancelled,     ///< 票据已取消：不得冒充完成
        RejectedLost,          ///< 票据已判 Lost
        RejectedStaleVersion,  ///< 迟到的结果版本与当前对象不符
        RejectedUnknown,       ///< 票据不属于本上下文 / 槽位代际不符 / 上下文已消亡
    };

    /// 共享状态块：由上下文与目录共同持有，owner 析构后仍可安全判「已消亡」。
    class ReleaseContextStore
    {
    public:

        struct Stats
        {
            uint32 pending           = 0;
            uint64 reserved          = 0;
            uint64 submitted         = 0;
            uint64 completed         = 0;
            uint64 cancelled         = 0;
            uint64 lost              = 0;
            uint64 rejected_capacity = 0;
            uint64 rejected_late     = 0;
        };

        struct Entry
        {
            ReleaseRequestState state = ReleaseRequestState::Free;
            uint64              request_id = 0;
            uint32              generation = 0;
            uint64              object_version = 0;
        };

    private:

        uint64      store_id  = 0;
        atom_uint32 alive     {1};
        uint32      capacity  = 0;
        uint64      next_request = 1;

        ValueArray<Entry> entries;
        Stats             stats;

        static uint64 NextStoreId() noexcept
        {
            static atom_uint64 counter {1};
            return counter.fetch_add(1);
        }

        Entry *FindEntry(const ReleaseTicket &ticket) noexcept
        {
            if (!ticket.IsValid() || ticket.context_id != store_id)
                return nullptr;

            if (ticket.slot >= capacity)
                return nullptr;

            Entry &entry = entries[static_cast<int>(ticket.slot)];

            if (entry.state == ReleaseRequestState::Free
                || entry.generation != ticket.generation
                || entry.request_id != ticket.request_id)
                return nullptr;

            return &entry;
        }

        const Entry *FindEntry(const ReleaseTicket &ticket) const noexcept
        {
            return const_cast<ReleaseContextStore *>(this)->FindEntry(ticket);
        }

    public:

        explicit ReleaseContextStore(const uint32 max_pending)
            : store_id(NextStoreId()),
              capacity(max_pending > 0 ? max_pending : 1)
        {
            for (uint32 i = 0; i < capacity; ++i)
            {
                Entry entry;
                entries.Add(entry);
            }
        }

        ~ReleaseContextStore()
        {
            // 违约关闭：未完成的请求一律按 Lost 记，绝不冒充完成。
            for (uint32 i = 0; i < capacity; ++i)
            {
                Entry &entry = entries[static_cast<int>(i)];

                if (entry.state == ReleaseRequestState::Reserved
                    || entry.state == ReleaseRequestState::Submitted)
                {
                    entry.state = ReleaseRequestState::Lost;
                    ++stats.lost;
                }
            }

            stats.pending = 0;
            alive.store(0u);
        }

        ReleaseContextStore(const ReleaseContextStore &) = delete;
        ReleaseContextStore &operator=(const ReleaseContextStore &) = delete;

        uint64 GetId() const noexcept { return store_id; }
        bool   IsAlive() const noexcept { return alive.load() != 0; }
        uint32 Capacity() const noexcept { return capacity; }

        Stats GetStats() const noexcept { return stats; }

        /**
         * 预留一个有界任务槽。失败（容量耗尽）不代表任何资源状态改变。
         *
         * @param object_version 当前对象版本；迟到结果必须带着同样的版本才会被接受。
         */
        bool Reserve(const uint64 object_version, ReleaseTicket &out_ticket) noexcept
        {
            for (uint32 i = 0; i < capacity; ++i)
            {
                Entry &entry = entries[static_cast<int>(i)];

                if (entry.state != ReleaseRequestState::Free
                    && entry.state != ReleaseRequestState::Completed
                    && entry.state != ReleaseRequestState::Cancelled
                    && entry.state != ReleaseRequestState::Lost)
                    continue;

                entry.state          = ReleaseRequestState::Reserved;
                entry.request_id     = next_request++;
                entry.generation    += 1;
                entry.object_version = object_version;

                out_ticket.context_id = store_id;
                out_ticket.request_id = entry.request_id;
                out_ticket.slot       = i;
                out_ticket.generation = entry.generation;

                ++stats.pending;
                ++stats.reserved;
                return true;
            }

            ++stats.rejected_capacity;
            out_ticket = ReleaseTicket();
            return false;
        }

        /// Reserved → Submitted。其它状态拒绝（不改变任何计数）。
        bool Submit(const ReleaseTicket &ticket) noexcept
        {
            Entry *entry = FindEntry(ticket);
            if (!entry || entry->state != ReleaseRequestState::Reserved)
                return false;

            entry->state = ReleaseRequestState::Submitted;
            ++stats.submitted;
            return true;
        }

        /**
         * 取消。只对 Reserved/Submitted 有效。
         *
         * 取消是「不再等待」，**不是**完成：票据此后不会被 AcceptResult 接受。
         */
        bool Cancel(const ReleaseTicket &ticket) noexcept
        {
            Entry *entry = FindEntry(ticket);
            if (!entry)
                return false;

            if (entry->state != ReleaseRequestState::Reserved
                && entry->state != ReleaseRequestState::Submitted)
                return false;

            entry->state = ReleaseRequestState::Cancelled;
            ++stats.cancelled;

            if (stats.pending > 0)
                --stats.pending;

            return true;
        }

        /// 标记无法证明完成（设备丢失/队列注销）。同样不是完成。
        bool MarkLost(const ReleaseTicket &ticket) noexcept
        {
            Entry *entry = FindEntry(ticket);
            if (!entry)
                return false;

            if (entry->state != ReleaseRequestState::Reserved
                && entry->state != ReleaseRequestState::Submitted)
                return false;

            entry->state = ReleaseRequestState::Lost;
            ++stats.lost;

            if (stats.pending > 0)
                --stats.pending;

            return true;
        }

        /**
         * 接受异步完成结果。
         *
         * 拒绝条件（全部可归因，绝不「猜完成」）：
         *   · 票据与槽位/代际/请求序不符 → RejectedUnknown
         *   · 已取消 → RejectedCancelled；已 Lost → RejectedLost
         *   · 已完成 → DuplicateResult（不得二次回写）
         *   · 结果携带的对象版本与请求时不同 → RejectedStaleVersion（迟到结果不得写进新对象）
         */
        ReleaseResultCode AcceptResult(const ReleaseTicket &ticket,
                                       const uint64 result_object_version) noexcept
        {
            Entry *entry = FindEntry(ticket);
            if (!entry)
            {
                ++stats.rejected_late;
                return ReleaseResultCode::RejectedUnknown;
            }

            switch (entry->state)
            {
                case ReleaseRequestState::Completed:
                    ++stats.rejected_late;
                    return ReleaseResultCode::DuplicateResult;

                case ReleaseRequestState::Cancelled:
                    ++stats.rejected_late;
                    return ReleaseResultCode::RejectedCancelled;

                case ReleaseRequestState::Lost:
                    ++stats.rejected_late;
                    return ReleaseResultCode::RejectedLost;

                default:
                    break;
            }

            if (entry->state != ReleaseRequestState::Reserved
                && entry->state != ReleaseRequestState::Submitted)
            {
                ++stats.rejected_late;
                return ReleaseResultCode::RejectedUnknown;
            }

            if (entry->object_version != result_object_version)
            {
                ++stats.rejected_late;
                return ReleaseResultCode::RejectedStaleVersion;
            }

            entry->state = ReleaseRequestState::Completed;
            ++stats.completed;

            if (stats.pending > 0)
                --stats.pending;

            return ReleaseResultCode::Accepted;
        }
    };

    /**
     * 进程级上下文目录：按稳定 ID 查找状态块。
     *
     * 迟到的回调只凭 ID 查找，不接触已经析构的上下文对象；owner 注销后查不到
     * 任何东西 —— 这比「保留一个可能悬空的 this」安全得多。
     */
    class ReleaseContextDirectory
    {
    public:

        static constexpr uint32 kMaxEntries = 4096;

    private:

        struct Entry
        {
            SharedPtr<ReleaseContextStore> store;
        };

        Entry       entries[kMaxEntries];
        atom_uint32 lock {0};
        atom_uint32 count {0};

        bool TryLock() noexcept
        {
            uint32 expected = 0;
            return lock.compare_exchange_strong(expected, 1u);
        }

        void Unlock() noexcept { lock.store(0u); }

        bool SpinLock() noexcept
        {
            uint32 spins = 0;
            while (!TryLock())
                if (++spins > (1u << 16))
                    return false;

            return true;
        }

    public:

        ReleaseContextDirectory() = default;

        ReleaseContextDirectory(const ReleaseContextDirectory &) = delete;
        ReleaseContextDirectory &operator=(const ReleaseContextDirectory &) = delete;

        bool Register(const SharedPtr<ReleaseContextStore> &store) noexcept
        {
            if (!store || store->GetId() == 0)
                return false;

            if (!SpinLock())
                return false;

            for (uint32 i = 0; i < kMaxEntries; ++i)
                if (entries[i].store.valid()
                    && entries[i].store->GetId() == store->GetId())
                {
                    Unlock();
                    return false;
                }

            for (uint32 i = 0; i < kMaxEntries; ++i)
                if (!entries[i].store.valid())
                {
                    entries[i].store = store;
                    count.fetch_add(1u);
                    Unlock();
                    return true;
                }

            Unlock();
            return false;
        }

        void Unregister(const uint64 id) noexcept
        {
            if (id == 0 || !SpinLock())
                return;

            for (uint32 i = 0; i < kMaxEntries; ++i)
                if (entries[i].store.valid() && entries[i].store->GetId() == id)
                {
                    entries[i].store = SharedPtr<ReleaseContextStore>();
                    count.fetch_sub(1u);
                    break;
                }

            Unlock();
        }

        SharedPtr<ReleaseContextStore> Find(const uint64 id) noexcept
        {
            if (id == 0)
                return SharedPtr<ReleaseContextStore>();

            if (!SpinLock())
                return SharedPtr<ReleaseContextStore>();

            SharedPtr<ReleaseContextStore> found;

            for (uint32 i = 0; i < kMaxEntries; ++i)
                if (entries[i].store.valid() && entries[i].store->GetId() == id)
                {
                    found = entries[i].store;
                    break;
                }

            Unlock();
            return found;
        }

        uint32 Count() const noexcept { return count.load(); }
    };

    inline ReleaseContextDirectory &GetReleaseContextDirectory() noexcept
    {
        static ReleaseContextDirectory directory;
        return directory;
    }

    /**
     * 上下文门面。持有状态块强引用并登记到目录；析构时注销。
     *
     * 身份来自状态块（单调递增 ID），不是 `this` —— 同址重建不会串号。
     */
    class ResourceReleaseContext
    {
    private:

        SharedPtr<ReleaseContextStore> store;

    public:

        explicit ResourceReleaseContext(const uint32 max_pending = 1024)
            : store(new ReleaseContextStore(max_pending))
        {
            GetReleaseContextDirectory().Register(store);
        }

        ~ResourceReleaseContext()
        {
            if (store)
                GetReleaseContextDirectory().Unregister(store->GetId());
        }

        ResourceReleaseContext(const ResourceReleaseContext &) = delete;
        ResourceReleaseContext &operator=(const ResourceReleaseContext &) = delete;

        uint64 GetId() const noexcept { return store ? store->GetId() : 0; }
        bool   IsAlive() const noexcept { return store.valid() && store->IsAlive(); }

        ReleaseContextStore::Stats GetStats() const noexcept
        {
            return store ? store->GetStats() : ReleaseContextStore::Stats();
        }

        bool Reserve(const uint64 object_version, ReleaseTicket &out) noexcept
        {
            return store ? store->Reserve(object_version, out) : false;
        }

        bool Submit(const ReleaseTicket &ticket) noexcept
        {
            return store ? store->Submit(ticket) : false;
        }

        bool Cancel(const ReleaseTicket &ticket) noexcept
        {
            return store ? store->Cancel(ticket) : false;
        }

        bool MarkLost(const ReleaseTicket &ticket) noexcept
        {
            return store ? store->MarkLost(ticket) : false;
        }

        ReleaseResultCode AcceptResult(const ReleaseTicket &ticket,
                                       const uint64 result_object_version) noexcept
        {
            return store ? store->AcceptResult(ticket, result_object_version)
                         : ReleaseResultCode::RejectedUnknown;
        }
    };

    /**
     * 迟到结果的入口：只凭上下文 ID 查目录，**不接触**任何上下文对象。
     *
     * 上下文已析构 ⇒ 查不到 ⇒ RejectedUnknown（安全拒绝，不是 UAF）。
     */
    inline ReleaseResultCode ApplyLateReleaseResult(const uint64 context_id,
                                                    const ReleaseTicket &ticket,
                                                    const uint64 result_object_version) noexcept
    {
        SharedPtr<ReleaseContextStore> store =
            GetReleaseContextDirectory().Find(context_id);

        if (!store)
            return ReleaseResultCode::RejectedUnknown;

        return store->AcceptResult(ticket, result_object_version);
    }
}//namespace hgl
