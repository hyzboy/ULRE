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

    /**
     * 释放请求的「来源身份」：设备、分配器与合法线程。
     *
     * 本类型不猜这些身份从哪来 —— 由调用方在预留时写入，完成时原样带回。
     * 三项全 0 表示「未声明」，不参与校验；只要声明过，就必须逐项相等，
     * 否则结果一定来自别的设备/别的分配器/别的线程，绝不能被当作完成证据。
     */
    struct ReleaseOrigin
    {
        uint64 device    = 0;
        uint64 allocator = 0;
        uint64 thread    = 0;

        bool IsDeclared() const noexcept
        {
            return device != 0 || allocator != 0 || thread != 0;
        }

        bool Matches(const ReleaseOrigin &other) const noexcept
        {
            return device == other.device && allocator == other.allocator
                && thread == other.thread;
        }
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
        RejectedNotSubmitted,  ///< 只预留未提交：不得冒充「已提交后完成」
        RejectedWrongOrigin,   ///< 结果的设备/分配器/线程与请求绑定的不一致
        RejectedClosed,        ///< 上下文已关闭：强引用还活着也不接受结果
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
            /// 只预留未提交就想冒充完成。
            uint64 rejected_not_submitted = 0;
            /// 结果来源（设备/分配器/线程）与请求绑定不符。
            uint64 rejected_wrong_origin  = 0;
            /// 上下文已关闭后到达的结果。
            uint64 rejected_closed        = 0;
            /// 目录注册失败（容量满/锁超时/重复）。
            uint64 rejected_unregistered  = 0;
        };

        struct Entry
        {
            ReleaseRequestState state = ReleaseRequestState::Free;
            uint64              request_id = 0;
            uint32              generation = 0;
            uint64              object_version = 0;
            /// 请求声明的来源；完成结果必须与之一致。
            ReleaseOrigin       origin;
        };

    private:

        uint64      store_id  = 0;
        atom_uint32 alive     {1};
        uint32      capacity  = 0;
        uint64      next_request = 1;

        /// 绑定的寿命域（设备/分配器/合法线程）。未绑定时不做来源校验。
        ReleaseOrigin binding;
        bool          bound = false;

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

        ~ReleaseContextStore() { MarkClosed(); }

        ReleaseContextStore(const ReleaseContextStore &) = delete;
        ReleaseContextStore &operator=(const ReleaseContextStore &) = delete;

        uint64 GetId() const noexcept { return store_id; }
        bool   IsAlive() const noexcept { return alive.load() != 0; }
        bool   IsClosed() const noexcept { return !IsAlive(); }
        uint32 Capacity() const noexcept { return capacity; }

        Stats GetStats() const noexcept { return stats; }

        /// 仅用于门面侧记账（如目录注册失败），调用方不得改状态。
        Stats &GetMutableStats() noexcept { return stats; }

        /**
         * 绑定寿命域：设备、分配器与合法线程的身份。
         *
         * 只允许在没有在途请求时绑定/改绑 —— 中途改绑会让已发出的请求无法判定
         * 结果是否来自合法来源。绑定后：来源不符的预留与结果一律拒绝。
         * 未绑定（三项全 0）表示本上下文不做来源校验。
         */
        bool BindLifetime(const ReleaseOrigin &origin) noexcept
        {
            if (!IsAlive() || stats.pending != 0 || !origin.IsDeclared())
                return false;

            binding = origin;
            bound   = true;
            return true;
        }

        bool GetBinding(ReleaseOrigin &out) const noexcept
        {
            if (!bound)
                return false;

            out = binding;
            return true;
        }

        /**
         * 关闭：未完成的请求一律按 Lost 记，之后任何结果都不再被接受。
         *
         * 幂等；由上下文析构显式调用，也作为状态块自身析构的兜底。
         */
        void MarkClosed() noexcept
        {
            // 先封口再结算：期间任何 AcceptResult 都只会看到「已关闭」。
            alive.store(0u);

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
        }

        /**
         * 预留一个有界任务槽。失败（容量耗尽/已关闭/来源不符）不代表任何资源状态改变。
         *
         * @param object_version 当前对象版本；迟到结果必须带着同样的版本才会被接受。
         * @param origin 实际执行释放的设备/分配器/线程身份（可留空表示不声明）。
         */
        bool Reserve(const uint64 object_version,
                     ReleaseTicket &out_ticket,
                     const ReleaseOrigin &origin = ReleaseOrigin()) noexcept
        {
            if (!IsAlive())
            {
                ++stats.rejected_closed;
                out_ticket = ReleaseTicket();
                return false;
            }

            if (bound && origin.IsDeclared() && !binding.Matches(origin))
            {
                ++stats.rejected_wrong_origin;
                out_ticket = ReleaseTicket();
                return false;
            }

            // 未声明来源时沿用上下文绑定的寿命域，校验口径保持一致。
            const ReleaseOrigin effective =
                origin.IsDeclared() ? origin : (bound ? binding : ReleaseOrigin());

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
                entry.origin         = effective;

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
         *   · 上下文已关闭 → RejectedClosed（强引用还在也不接受）
         *   · 票据与槽位/代际/请求序不符 → RejectedUnknown
         *   · 已取消 → RejectedCancelled；已 Lost → RejectedLost
         *   · 已完成 → DuplicateResult（不得二次回写）
         *   · 只预留未提交 → RejectedNotSubmitted（Reserved 不是已提交）
         *   · 结果来源与请求绑定的设备/分配器/线程不符 → RejectedWrongOrigin
         *   · 结果携带的对象版本与请求时不同 → RejectedStaleVersion（迟到结果不得写进新对象）
         */
        ReleaseResultCode AcceptResult(const ReleaseTicket &ticket,
                                       const uint64 result_object_version,
                                       const ReleaseOrigin &result_origin = ReleaseOrigin()) noexcept
        {
            if (!IsAlive())
            {
                ++stats.rejected_closed;
                return ReleaseResultCode::RejectedClosed;
            }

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

            // Reserved 只代表「排上了队」，不代表已提交给设备/队列，
            // 因此不能凭它认定释放已经完成。
            if (entry->state == ReleaseRequestState::Reserved)
            {
                ++stats.rejected_not_submitted;
                return ReleaseResultCode::RejectedNotSubmitted;
            }

            if (entry->state != ReleaseRequestState::Submitted)
            {
                ++stats.rejected_late;
                return ReleaseResultCode::RejectedUnknown;
            }

            // 结果来源必须与请求时绑定的寿命域一致，否则它可能来自别的设备/
            // 别的分配器/别的线程，不能当作本请求的完成证据。
            if (entry->origin.IsDeclared() && !entry->origin.Matches(result_origin))
            {
                ++stats.rejected_wrong_origin;
                return ReleaseResultCode::RejectedWrongOrigin;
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
        atom_uint64 register_failures    {0};
        atom_uint64 unregister_failures  {0};
        atom_uint64 misses               {0};

        bool TryLock() noexcept
        {
            uint32 expected = 0;
            return lock.compare_exchange_strong(expected, 1u);
        }

        void Unlock() noexcept { lock.store(0u); }

        void NoteRegisterFailure() noexcept { register_failures.fetch_add(1u); }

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

        /**
         * 登记状态块。失败一律显式返回 false（可判定，不静默）：
         * 无效 store / 锁超时 / ID 重复 / 目录已满。
         */
        bool Register(const SharedPtr<ReleaseContextStore> &store) noexcept
        {
            if (!store || store->GetId() == 0)
            {
                NoteRegisterFailure();
                return false;
            }

            if (!SpinLock())
            {
                NoteRegisterFailure();
                return false;
            }

            for (uint32 i = 0; i < kMaxEntries; ++i)
                if (entries[i].store.valid()
                    && entries[i].store->GetId() == store->GetId())
                {
                    Unlock();
                    NoteRegisterFailure();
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
            NoteRegisterFailure();
            return false;
        }

        /**
         * 注销。返回 false 表示「没能注销」（无效 ID / 锁超时 / 查无此项），
         * 调用方必须能判定，不能假定已摘除。
         */
        bool Unregister(const uint64 id) noexcept
        {
            if (id == 0 || !SpinLock())
            {
                if (id != 0)
                    unregister_failures.fetch_add(1u);
                return false;
            }

            bool removed = false;

            for (uint32 i = 0; i < kMaxEntries; ++i)
                if (entries[i].store.valid() && entries[i].store->GetId() == id)
                {
                    entries[i].store = SharedPtr<ReleaseContextStore>();
                    count.fetch_sub(1u);
                    removed = true;
                    break;
                }

            Unlock();

            if (!removed)
                unregister_failures.fetch_add(1u);

            return removed;
        }

        /// 是否已登记（可判定注册是否成功，不必靠「能不能查到」猜）。
        bool IsRegistered(const uint64 id) noexcept
        {
            if (id == 0 || !SpinLock())
                return false;

            bool found = false;

            for (uint32 i = 0; i < kMaxEntries; ++i)
                if (entries[i].store.valid() && entries[i].store->GetId() == id)
                {
                    found = true;
                    break;
                }

            Unlock();
            return found;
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

            // 查不到 = owner 已注销，迟到的结果将无处可写；显式记账便于归因。
            if (!found)
                misses.fetch_add(1u);

            Unlock();
            return found;
        }

        uint32 Count() const noexcept { return count.load(); }
        uint64 RegisterFailureCount() const noexcept { return register_failures.load(); }
        uint64 UnregisterFailureCount() const noexcept { return unregister_failures.load(); }
        uint64 LookupMissCount() const noexcept { return misses.load(); }
    };

    inline ReleaseContextDirectory &GetReleaseContextDirectory() noexcept
    {
        static ReleaseContextDirectory directory;
        return directory;
    }

    /**
     * 上下文门面。持有状态块强引用并登记到目录；析构或 Close() 时先封口再注销。
     *
     * 身份来自状态块（单调递增 ID），不是 `this` —— 同址重建不会串号。
     */
    class ResourceReleaseContext
    {
    private:

        SharedPtr<ReleaseContextStore> store;
        /// 目录中是否仍有本上下文的条目（注册失败 / 注销失败的显式判据）。
        bool listed = false;

    public:

        explicit ResourceReleaseContext(const uint32 max_pending = 1024)
            : store(new ReleaseContextStore(max_pending))
        {
            listed = GetReleaseContextDirectory().Register(store);
        }

        ~ResourceReleaseContext()
        {
            if (store)
            {
                // 先封口再注销：即使迟到的回调已经拿到状态块强引用，
                // 也只会得到 RejectedClosed，不会把「完成」写进已死的上下文。
                store->MarkClosed();
                GetReleaseContextDirectory().Unregister(store->GetId());
            }
        }

        ResourceReleaseContext(const ResourceReleaseContext &) = delete;
        ResourceReleaseContext &operator=(const ResourceReleaseContext &) = delete;

        uint64 GetId() const noexcept { return store ? store->GetId() : 0; }
        bool   IsAlive() const noexcept { return store.valid() && store->IsAlive(); }

        /// 目录登记是否成功（失败时不得用它承载在途释放）。
        bool IsRegistered() const noexcept { return listed; }

        /// 可用于新的预留：状态块有效、已在目录登记、且尚未关闭。
        bool IsUsable() const noexcept
        {
            return store.valid() && listed && store->IsAlive();
        }

        /// 供持有者（如槽位表）以弱引用绑定，不保留上下文裸指针。
        const SharedPtr<ReleaseContextStore> &GetStore() const noexcept { return store; }

        /// 绑定设备 / 分配器 / 合法线程身份；有在途请求时不允许改绑。
        bool BindLifetime(const ReleaseOrigin &origin) noexcept
        {
            return store ? store->BindLifetime(origin) : false;
        }

        bool GetBinding(ReleaseOrigin &out) const noexcept
        {
            return store ? store->GetBinding(out) : false;
        }

        ReleaseContextStore::Stats GetStats() const noexcept
        {
            return store ? store->GetStats() : ReleaseContextStore::Stats();
        }

        /**
         * 显式关闭：未完成的请求按 Lost 记，之后的结果全部拒收。
         *
         * 返回 false = 没能干净关闭（已关闭过，或目录注销失败）。
         */
        bool Close() noexcept
        {
            if (!store || !store->IsAlive())
                return false;

            store->MarkClosed();

            if (!listed)
                return true;

            listed = !GetReleaseContextDirectory().Unregister(store->GetId());
            return !listed;
        }

        /**
         * 预留一次释放任务。
         *
         * 未登记到目录时直接拒绝：迟到结果将无法凭 ID 回流，在途计数会永久
         * 卡住关闭流程，这种上下文不能用来承载释放任务。
         */
        bool Reserve(const uint64 object_version,
                     ReleaseTicket &out,
                     const ReleaseOrigin &origin = ReleaseOrigin()) noexcept
        {
            if (!store)
                return false;

            if (!listed)
            {
                ++store->GetMutableStats().rejected_unregistered;
                out = ReleaseTicket();
                return false;
            }

            return store->Reserve(object_version, out, origin);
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
                                       const uint64 result_object_version,
                                       const ReleaseOrigin &result_origin = ReleaseOrigin()) noexcept
        {
            return store ? store->AcceptResult(ticket, result_object_version, result_origin)
                         : ReleaseResultCode::RejectedUnknown;
        }
    };

    /**
     * 迟到结果的入口：只凭上下文 ID 查目录，**不接触**任何上下文对象。
     *
     * 上下文已析构 ⇒ 查不到 ⇒ RejectedUnknown（安全拒绝，不是 UAF）。
     * 查到但已关闭 ⇒ RejectedClosed。结果来源与请求绑定不符 ⇒ RejectedWrongOrigin。
     */
    inline ReleaseResultCode ApplyLateReleaseResult(const uint64 context_id,
                                                    const ReleaseTicket &ticket,
                                                    const uint64 result_object_version,
                                                    const ReleaseOrigin &result_origin = ReleaseOrigin()) noexcept
    {
        SharedPtr<ReleaseContextStore> store =
            GetReleaseContextDirectory().Find(context_id);

        if (!store)
            return ReleaseResultCode::RejectedUnknown;

        return store->AcceptResult(ticket, result_object_version, result_origin);
    }
}//namespace hgl
