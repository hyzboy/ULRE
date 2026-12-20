#pragma once

/**
 * ResourceLifecycleCore —— 托管资源生命周期的唯一协调器实现。
 *
 * 背景：`BufferLifecycleBook`（BufferTag 专用）与 `ResourceRetireBook<Tag>` 各自实现
 * 了一遍「记录表 + 闭入快照 + 图关闭票据 + 登记/受理/移除 + 泵动」。两套实现的
 * 锁序、探针语义与票据规则必须逐字一致，否则同一进程里不同资源类别会出现
 * 「一个簿已闭入、另一个还能挂新依赖」的分裂。本类把这份机制收敛到一处，
 * 两个既有簿改为薄外观（保留各自公开 API 与枚举名）。
 *
 * 职责边界（不得越权）：
 *   · 只保存身份与责任，**不拥有载荷、不销毁载荷**；
 *   · 不保存 GPU 提交 token，执行器必须在泵动当帧自行取得真实证据；
 *   · 不受理不等于失败移交：拒绝时任何状态都不改变，责任仍在调用方。
 *
 * 锁序（不可改）：
 *   entries_lock → closing_lock
 *   entries_lock → graph.serial
 *   graph.serial → closing_lock        （探针路径，**不得触碰 entries**）
 *
 * 绝对禁止：持 `entries_lock` 调用执行器 —— 执行器会销毁载荷并回调管理器的
 * Release，从而嵌套泵动本簿。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/type/Smart.h>`。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/core/ResourceOrphanLedger.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/Smart.h>
#include <hgl/sync/Mutex.h>

namespace hgl
{
    /**
     * 受理结论（两个外观簿的并集）。
     *
     * `AlreadyAccepted` 与 `AlreadyPending` 是同一状态的两个历史拼写，取同值可让
     * 两边的 `switch` 与比较继续编译，同时不引入第二个运行期状态。
     */
    enum class LifecycleAccept : uint8
    {
        Accepted             = 0,   ///< 已受理：记录已保存，身份进入 Closing
        AlreadyPending       = 1,   ///< 幂等：同一身份已受理
        AlreadyAccepted      = AlreadyPending,
        ContextConflict      = 2,   ///< 同一身份由不同 user/owner 受理：未修改任何状态
        RejectedInvalid      = 3,   ///< 句柄结构无效
        RejectedCapacity     = 4,   ///< 容量不足/扩容失败：未受理
        RejectedUnavailable  = 5,   ///< 依赖图或权威不可用
        RejectedStale        = 6,   ///< 身份已失效或种类错误
        RejectedClosing      = 7,   ///< 已由其他退休路径关闭准入
        RejectedUnregistered = 8,   ///< 未在发布前登记（不属于本协调器）
        RejectedWrongDomain  = 9,   ///< 域不匹配
        RejectedDuplicate    = 10,  ///< 同一身份重复登记
    };

    inline const char *GetLifecycleAcceptName(const LifecycleAccept status) noexcept
    {
        switch (status)
        {
            case LifecycleAccept::Accepted:             return "Accepted";
            case LifecycleAccept::AlreadyPending:       return "AlreadyPending";
            case LifecycleAccept::ContextConflict:      return "ContextConflict";
            case LifecycleAccept::RejectedInvalid:      return "RejectedInvalid";
            case LifecycleAccept::RejectedCapacity:     return "RejectedCapacity";
            case LifecycleAccept::RejectedUnavailable:  return "RejectedUnavailable";
            case LifecycleAccept::RejectedStale:        return "RejectedStale";
            case LifecycleAccept::RejectedClosing:      return "RejectedClosing";
            case LifecycleAccept::RejectedUnregistered: return "RejectedUnregistered";
            case LifecycleAccept::RejectedWrongDomain:  return "RejectedWrongDomain";
            case LifecycleAccept::RejectedDuplicate:    return "RejectedDuplicate";
            default:                                    return "Unknown";
        }
    }

    /**
     * 执行结论。`RejectedStale` 是 `Stale` 的历史拼写（同值），两个外观簿因此
     * 都能保留原有枚举成员名。
     */
    enum class LifecycleExecute : uint8
    {
        Retired       = 0,   ///< 已受理并失效身份（物理回收可由退休环继续）
        Waiting       = 1,   ///< 仍缺证据（份额/借用/提交）：保留记录
        Stale         = 2,   ///< 身份已由别处证明失效：移除记录，不计执行成功
        RejectedStale = Stale,
    };

    inline const char *GetLifecycleExecuteName(const LifecycleExecute status) noexcept
    {
        switch (status)
        {
            case LifecycleExecute::Retired: return "Retired";
            case LifecycleExecute::Waiting: return "Waiting";
            case LifecycleExecute::Stale:   return "Stale";
            default:                        return "Unknown";
        }
    }

    /// 执行器与份额来源。函数指针 + `void *`：不引入 `std::function`。
    template<typename Tag>
    struct LifecycleDriver
    {
        using Handle   = ResourceHandle<Tag>;
        using ShareFn  = uint32 (*)(void *owner, Handle handle);
        using ExecuteFn = LifecycleExecute (*)(void *owner, Handle handle, void *user);

        void       *owner       = nullptr;
        ShareFn     live_shares = nullptr;   ///< 返回仍持有效份额的消费者数；nullptr = 不检查份额
        ExecuteFn   execute     = nullptr;   ///< 必填；返回 Waiting 表示责任已接管、下轮重试
    };

    /// 一轮泵动的归因（计数都是「本轮」）。
    struct LifecycleReport
    {
        uint32 records_before       = 0;
        uint32 closing              = 0;
        uint32 waiting_shares       = 0;
        uint32 waiting_dependencies = 0;
        uint32 waiting_unknown      = 0;
        uint32 waiting_evidence     = 0;
        uint32 retired              = 0;
        uint32 stale                = 0;
        uint32 records_after        = 0;

        bool Clean() const noexcept { return records_after == 0; }
    };

    /// 累计统计（两个外观簿的并集，由外观各自投影）。
    struct LifecycleStats
    {
        uint64 registered          = 0;
        uint64 accepted            = 0;
        uint64 already_pending     = 0;
        uint64 context_conflicts   = 0;
        uint64 rejected_invalid    = 0;
        uint64 rejected_capacity   = 0;
        uint64 rejected_other      = 0;
        uint64 pump_rounds         = 0;
        uint64 retired             = 0;
        uint64 stale_removed       = 0;
        uint64 waited_shares       = 0;
        uint64 waited_dependencies = 0;
        uint64 waited_unknown      = 0;
        uint64 waited_evidence     = 0;
        uint64 close_marks         = 0;
        uint64 forgotten           = 0;
        uint32 live                = 0;
        uint32 pending             = 0;
        uint32 peak_live           = 0;
        uint32 peak_pending        = 0;
        uint32 waiting_dependents  = 0;   ///< 最近一轮
        uint32 waiting_evidence    = 0;   ///< 最近一轮
        uint32 waiting_unknown     = 0;   ///< 最近一轮
    };

    /**
     * 统一生命周期协调器。
     *
     * 两条受理路径：
     *   · `Register()` 先建记录、`RequestRetirement()` 只改状态（发布前预留容量，
     *     受理时不再分配 ⇒ 析构路径不会因满表丢责任）；Buffer 使用这条。
     *   · `Request()` 直接分配记录（带容量上限与孤儿责任预留）；字体等使用这条。
     * 两者共用同一份记录表、同一套闭入票据与同一个 `Pump()`。
     */
    template<typename Tag>
    class ResourceLifecycleCore
    {
    public:

        using Handle     = ResourceHandle<Tag>;
        using Driver     = LifecycleDriver<Tag>;
        using ExecuteFn  = typename Driver::ExecuteFn;

        /// 历史兼容常量：默认生产不启用硬预算；显式设置时它仍是有限预算。
        static constexpr uint32 kDefaultCapacity = 1024;
        static constexpr int    kMaxRecordCount = 0x7fffffff;

    public:

        struct Entry
        {
            Handle   handle;
            void    *user            = nullptr;
            bool     closing         = false;
            bool     closing_claimed = false;
            uint64   closing_serial  = 0;

            /// 孤儿责任：受理时由份额注册表随责任转入；记录真正移除时归还。
            uint64   owner_id        = 0;
            OrphanReservation reservation = 0;

            /// 已执行结论（`Waiting` = 尚未执行）。执行器给出终态后不再重复调用。
            LifecycleExecute terminal = LifecycleExecute::Waiting;

            bool HoldsReservation() const noexcept { return reservation != 0; }
        };

    public:

        /**
         * 只读诊断：直接暴露记录表的数组指针（**仅拥有者线程、无并发写**时可用）。
         *
         * 责任路径与跨线程读一律使用 `PendingCount()` / `Visit()`；本入口只服务于
         * 既有诊断/契约用例（越界析构凭据归属），不得在并发发行/泵动期间调用。
         */
        const ValueArray<Entry> *GetEntriesForDiagnostics() const noexcept { return &entries; }

    private:

        ValueArray<Entry> entries;

        /**
         * 记录表的唯一同步边界。
         *
         * 份额发行路径的调用方可能不在拥有者线程（外部/工具代码会问「还能不能发
         * 份额」），而登记/受理/泵动删除发生在拥有者线程。无锁共享同一份可变数组
         * 时，读侧可能在读数量与取下标之间被删除或扩容穿过。
         *
         * 因此所有 `entries` 访问都在本锁内；临界区只做表内拷贝/改动：
         *   · **绝不持锁调用执行器**；
         *   · 跨调用需要的记录先拷贝，回写/删除一律按句柄重新定位。
         */
        mutable hgl::Mutex entries_lock;

        /**
         * 已受理身份的「闭入快照」，供依赖图探针在图的串行边界内读取。
         *
         * 探针运行在 `graph.serial` 内，而 entries 的同步边界是 `entries_lock`
         * （锁序 `entries_lock → graph.serial`）。让探针遍历 entries 既会反向嵌套
         * 锁，也会读一块会扩容搬家的内存。容量在登记/直接受理前按总记录数预配，
         * 正常路径不因闭入数量增长而分配；只有不变量异常才置 overflow 保守拒绝。
         */
        mutable hgl::Mutex closing_lock;
        ValueArray<ResourceRef> closing_refs;
        bool                 closing_overflow = false;

        ResourceUnloadAdmission admission;
        SharedPtr<ResourceDependencyGraphCookie> lifetime;

        bool   capacity_limit_enabled = false;  ///< 默认无测试硬预算
        uint32 capacity_limit = kDefaultCapacity;
        bool   inject_record_growth_failure = false;
        bool   inject_closing_growth_failure = false;
        uint64 bound_domain   = 0;

        mutable LifecycleStats stats;

        // ── 内部工具（调用者持 entries_lock 的版本不加锁）────────────────────

        int FindLocked(const Handle handle) const noexcept
        {
            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].handle == handle)
                    return i;

            return -1;
        }

        ResourceDependencyGraph *ResolveGraph() const noexcept
        {
            // 原子读：与图析构的置空写入不构成数据竞争。
            // 调用窗口仍按本类的拥有者线程契约串行（销毁图前先停止泵动）。
            return lifetime ? lifetime->graph.load(std::memory_order_acquire) : nullptr;
        }

        static int GrowCapacityTarget(const int current, const int needed) noexcept
        {
            int target = current > 0 ? current : 8;

            if (target < 8)
                target = 8;

            while (target < needed)
            {
                if (target > kMaxRecordCount / 2)
                {
                    target = needed;
                    break;
                }

                target *= 2;
            }

            return target;
        }

        /// 调用者必须持 `entries_lock`。记录与闭入快照都按总记录数预配。
        bool EnsureCapacityLocked(const int needed) noexcept
        {
            if (needed <= 0 || needed > kMaxRecordCount)
                return false;

            if (inject_record_growth_failure)
                return false;

            try
            {
                if (entries.GetAllocCount() < needed)
                    entries.Reserve(GrowCapacityTarget(entries.GetAllocCount(), needed));
            }
            catch (...)
            {
                return false;
            }

            {
                // ProbeClosing 只持 closing_lock 读取快照；扩容必须同锁，避免悬垂读。
                hgl::MutexLock closing_guard(&closing_lock);

                if (inject_closing_growth_failure)
                    return false;

                try
                {
                    if (closing_refs.GetAllocCount() < needed)
                        closing_refs.Reserve(GrowCapacityTarget(closing_refs.GetAllocCount(), needed));
                }
                catch (...)
                {
                    return false;
                }
            }

            return true;
        }

        bool MarkClosingRef(const Handle handle) noexcept
        {
            hgl::MutexLock guard(&closing_lock);

            const ResourceRef ref = ResourceRef::Of(handle);

            for (int i = 0; i < closing_refs.GetCount(); ++i)
                if (closing_refs[i] == ref)
                    return true;

            if (closing_refs.GetCount() >= closing_refs.GetAllocCount())
            {
                closing_overflow = true;
                return false;
            }

            try
            {
                closing_refs.Add(ref);
                return true;
            }
            catch (...)
            {
                closing_overflow = true;
                return false;
            }
        }

        void UnmarkClosingRef(const Handle handle) noexcept
        {
            hgl::MutexLock guard(&closing_lock);

            const ResourceRef ref = ResourceRef::Of(handle);

            for (int i = closing_refs.GetCount() - 1; i >= 0; --i)
                if (closing_refs[i] == ref)
                {
                    closing_refs.Delete(i, 1);
                    return;
                }
        }

        /// 记录被真正移除时归还它持有的孤儿容量凭据（恰好一次）。
        void ReleaseRecordReservation(Entry &entry) noexcept
        {
            if (entry.reservation == 0)
                return;

            const OrphanReservation reservation = entry.reservation;
            entry.reservation = 0;
            ResourceHolderOrphanLedger<Tag>::Instance().ReleaseReservation(reservation);
        }

        /// 调用者必须持 `entries_lock`。
        void RemoveLocked(const int index) noexcept
        {
            // 先摘闭入快照，再删记录：否则快照会留下一个已不存在的身份，
            // 让该身份换代后的新记录永远被探针判为「已闭入」。
            UnmarkClosingRef(entries[index].handle);
            ReleaseRecordReservation(entries[index]);
            entries.Delete(index, 1);
        }

        /// 回撤未被图票据确认的直接请求：凭据仍属调用方，不得释放。
        void RollbackProvisionalLocked(const int index) noexcept
        {
            if (index < 0 || index >= entries.GetCount())
                return;

            UnmarkClosingRef(entries[index].handle);
            entries.Delete(index, 1);
        }

        /// 调用者必须持 `entries_lock`。
        void SyncStatsLocked() const noexcept
        {
            uint32 closing = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].closing)
                    ++closing;

            stats.live    = static_cast<uint32>(entries.GetCount()) - closing;
            stats.pending = closing;

            if (stats.live > stats.peak_live)
                stats.peak_live = stats.live;

            if (stats.pending > stats.peak_pending)
                stats.peak_pending = stats.pending;
        }

        /**
         * 依赖图闭入探针：已受理的身份立刻拒绝新依赖边。
         *
         * 探针在图的串行边界内调用，因此**不得触碰 entries**（反向嵌套），
         * 只读专门维护的 `closing_refs` 快照，除 `closing_lock` 外不等待、不分配。
         */
        static bool ProbeClosing(void *user, const ResourceRef ref) noexcept
        {
            const ResourceLifecycleCore *const self =
                static_cast<const ResourceLifecycleCore *>(user);

            if (!self || !ref.IsValid())
                return false;

            hgl::MutexLock guard(&self->closing_lock);

            if (self->closing_overflow)
                return true;

            for (int i = 0; i < self->closing_refs.GetCount(); ++i)
                if (self->closing_refs[i] == ref)
                    return true;

            return false;
        }

        /**
         * 在受理边界内取得图关闭票据；失败不撤销受理，由 Pump 重试。
         *
         * 调用者必须持 `entries_lock`：票据与记录状态必须在同一临界区落地。
         */
        ResourceDependencyGraph::ClosingClaim TryClaimClosing(Entry &entry) noexcept
        {
            if (entry.closing_claimed)
                return ResourceDependencyGraph::ClosingClaim::Accepted;

            ResourceDependencyGraph *const live_graph = ResolveGraph();

            if (!live_graph)
                return ResourceDependencyGraph::ClosingClaim::AuthorityUnavailable;

            uint64 serial = 0;

            const ResourceDependencyGraph::ClosingClaim claim =
                live_graph->ClaimClosing(ResourceRef::Of(entry.handle), serial);

            if (claim == ResourceDependencyGraph::ClosingClaim::Accepted)
            {
                entry.closing_claimed = true;
                entry.closing_serial  = serial;
            }

            return claim;
        }

        bool FinishClosing(ResourceDependencyGraph *live_graph, const Entry &entry) noexcept
        {
            return live_graph && entry.closing_claimed &&
                   live_graph->FinishClosing(ResourceRef::Of(entry.handle), entry.closing_serial);
        }

        void DetachProbe() noexcept
        {
            // 寿命门内撤装：图若已析构只看到空图，若正在析构则等本次调用退出。
            ResourceDependencyGraphCallScope scope(lifetime);

            if (ResourceDependencyGraph *live_graph = scope.Get())
                live_graph->RemoveExternalClosingProbe(&ProbeClosing, this);
        }

    public:

        ResourceLifecycleCore() = default;

        ~ResourceLifecycleCore()
        {
            // 图若已先行析构，信标里的指针为空：探头随图消失，不得回访。
            DetachProbe();

            // 仍有记录：责任不能随簿消失。经份额注册表受理的记录转回持久台账，
            // 由宿主收尾逐条报告；其余记录只归还容量凭据。
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (entries[i].owner_id != 0)
                    ResourceHolderOrphanLedger<Tag>::Instance().Record(
                        entries[i].owner_id, entries[i].handle, 0, 0, entries[i].reservation);
                else
                    ReleaseRecordReservation(entries[i]);
            }
        }

        ResourceLifecycleCore(const ResourceLifecycleCore &) = delete;
        ResourceLifecycleCore &operator=(const ResourceLifecycleCore &) = delete;

        // ── 绑定与寿命 ────────────────────────────────────────────────────

        /**
         * 绑定依赖图（可选管理域）。必须取得图寿命信标；失败即保持未绑定并
         * fail-closed（未绑定 ⇒ 受理一律拒绝）。
         */
        bool Bind(ResourceDependencyGraph &dependency_graph, const uint64 domain = 0) noexcept
        {
            if (bound_domain != 0 && domain != 0 && bound_domain != domain)
                return false;

            {
                hgl::MutexLock guard(&entries_lock);

                if (!entries.IsEmpty())
                    return false;
            }

            SharedPtr<ResourceDependencyGraphCookie> shared = dependency_graph.ShareLifetime();

            if (!shared)
                return false;

            if (!admission.Bind(dependency_graph))
                return false;

            // 闭入探针与受理同一边界：票据分配失败也不能让新依赖者挂上来。
            if (!dependency_graph.AddExternalClosingProbe(&ProbeClosing, this))
                return false;

            lifetime     = shared;
            bound_domain = domain;
            return true;
        }

        bool HasLifetimeProof() const noexcept { return lifetime.valid(); }
        bool IsBound() const noexcept { return GraphProvenAlive(); }
        uint64 BoundDomain() const noexcept { return bound_domain; }

        /// 可选地绑定唯一管理域；非空表不能改变域，绑定不可撤销。
        bool BindDomain(const uint64 domain) noexcept
        {
            if (domain == 0 || (bound_domain != 0 && bound_domain != domain))
                return false;

            {
                hgl::MutexLock guard(&entries_lock);

                if (bound_domain == 0 && !entries.IsEmpty())
                    return false;
            }

            bound_domain = domain;
            return true;
        }

        /// 只有信标能证明图仍在世；无信标一律按「无法证明」处理。
        bool GraphProvenAlive() const noexcept
        {
            return lifetime &&
                   lifetime->graph.load(std::memory_order_acquire) != nullptr;
        }

        /**
         * 该身份当前是否仍被别的资源依赖（只读普查）。
         *
         * 图不可用或查询失败 ⇒ 返回 true（保守：不得据此放行）。
         */
        bool HasDependents(const Handle handle) const
        {
            if (!GraphProvenAlive())
                return true;

            UnloadAdmission state = UnloadAdmission::InvalidTarget;
            const ResourceDependencyGraph::DependencySet snapshot =
                admission.PrepareSet(ResourceRef::Of(handle), state);

            if (!snapshot.valid)
                return true;

            return snapshot.count != 0;
        }

        // ── 登记（发布前）──────────────────────────────────────────────

        /// 发布前预留一条记录及闭入快照容量：这是「受理时不再分配」的前提。
        bool Reserve() noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            if (entries.GetCount() >= kMaxRecordCount)
                return false;

            return EnsureCapacityLocked(entries.GetCount() + 1);
        }

        /**
         * 登记刚提交的身份：记录必须在句柄交付给调用方之前建立。
         * 失败 ⇒ 调用方必须撤销登记且不得交付句柄。
         */
        LifecycleAccept Register(const Handle handle)
        {
            if (!handle.IsValid())
                return LifecycleAccept::RejectedInvalid;

            if (static_cast<uint8>(handle.GetKind()) !=
                static_cast<uint8>(ResourceKindOf<Tag>::value))
                return LifecycleAccept::RejectedInvalid;

            if (bound_domain != 0 && handle.Domain() != bound_domain)
                return LifecycleAccept::RejectedWrongDomain;

            hgl::MutexLock guard(&entries_lock);

            if (FindLocked(handle) >= 0)
                return LifecycleAccept::RejectedDuplicate;

            if (entries.GetCount() >= kMaxRecordCount)
                return LifecycleAccept::RejectedCapacity;

            if (!EnsureCapacityLocked(entries.GetCount() + 1))
                return LifecycleAccept::RejectedCapacity;

            Entry entry;
            entry.handle = handle;

            try
            {
                if (entries.Add(entry) < 0)
                    return LifecycleAccept::RejectedCapacity;
            }
            catch (...)
            {
                return LifecycleAccept::RejectedCapacity;
            }

            ++stats.registered;
            SyncStatsLocked();
            return LifecycleAccept::Accepted;
        }

        /// 撤销一条尚未受理退休的记录（创建回滚用）。
        bool Forget(const Handle handle) noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            const int index = FindLocked(handle);

            if (index < 0 || entries[index].closing)
                return false;

            RemoveLocked(index);
            ++stats.forgotten;
            SyncStatsLocked();
            return true;
        }

        // ── 受理 ─────────────────────────────────────────────────────────

        /**
         * 受理退休意图（幂等）。要求身份已登记（Buffer 使用这条）。
         *
         * 受理后新份额与新依赖都被拒绝；已有消费者仍可完成并归还。
         * 本方法**不失效身份、不摘载荷、不销毁**。
         */
        LifecycleAccept RequestRetirement(const Handle handle, void *user = nullptr)
        {
            if (!handle.IsValid())
                return LifecycleAccept::RejectedInvalid;

            if (static_cast<uint8>(handle.GetKind()) !=
                static_cast<uint8>(ResourceKindOf<Tag>::value))
                return LifecycleAccept::RejectedInvalid;

            if (bound_domain != 0 && handle.Domain() != bound_domain)
                return LifecycleAccept::RejectedWrongDomain;

            hgl::MutexLock guard(&entries_lock);

            const int index = FindLocked(handle);

            if (index < 0)
                return LifecycleAccept::RejectedUnregistered;

            Entry &entry = entries[index];

            if (entry.closing)
            {
                ++stats.already_pending;
                return LifecycleAccept::AlreadyPending;
            }

            entry.closing = true;
            entry.user    = user;

            // 闭入快照必须先于票据尝试落地：票据失败时新依赖者仍会被拒绝。
            MarkClosingRef(handle);
            TryClaimClosing(entry);

            ++stats.accepted;
            SyncStatsLocked();
            return LifecycleAccept::Accepted;
        }

        /**
         * 直接受理一条退休请求（自主分配记录；字体等使用这条）。
         *
         * `reservation` 表示调用方随责任转入一份台账容量凭据；受理成功后才随
         * 记录接管，记录被真正移除时归还，簿先析构时由台账消费。重复受理时若
         * 已有记录持有**不同**凭据，说明同一责任出现两个承接者，按冲突处理，
         * 不静默丢弃任何一份。预配或图票据失败时责任未移交，不得释放该凭据。
         */
        LifecycleAccept Request(const Handle handle, void *user = nullptr,
                                const uint64 owner_id = 0,
                                const OrphanReservation reservation = 0)
        {
            if (!handle.IsValid() || (bound_domain != 0 && handle.Domain() != bound_domain))
            {
                ++stats.rejected_invalid;
                return LifecycleAccept::RejectedInvalid;
            }

            hgl::MutexLock guard(&entries_lock);

            const int existing_index = FindLocked(handle);

            if (existing_index >= 0)
            {
                Entry &existing = entries[existing_index];

                ++stats.already_pending;

                // 事务式接管：先判定，再（必要时）绑定。冲突时任何字段都不改。
                if (existing.user != user)
                {
                    ++stats.context_conflicts;
                    return LifecycleAccept::ContextConflict;
                }

                if (existing.owner_id != 0 && owner_id != 0 && existing.owner_id != owner_id)
                {
                    ++stats.context_conflicts;
                    return LifecycleAccept::ContextConflict;
                }

                if (reservation != 0 && existing.reservation != 0 &&
                    existing.reservation != reservation)
                {
                    ++stats.context_conflicts;
                    return LifecycleAccept::ContextConflict;
                }

                if (existing.owner_id == 0 && owner_id != 0)
                    existing.owner_id = owner_id;

                if (reservation != 0 && existing.reservation == 0)
                    existing.reservation = reservation;

                return LifecycleAccept::AlreadyPending;
            }

            ResourceDependencyGraph *const live_graph = ResolveGraph();

            if (!live_graph)
                return LifecycleAccept::RejectedUnavailable;

            if (capacity_limit_enabled &&
                static_cast<uint32>(entries.GetCount()) >= capacity_limit)
            {
                ++stats.rejected_capacity;
                return LifecycleAccept::RejectedCapacity;
            }

            if (entries.GetCount() >= kMaxRecordCount ||
                !EnsureCapacityLocked(entries.GetCount() + 1))
            {
                ++stats.rejected_capacity;
                return LifecycleAccept::RejectedCapacity;
            }

            Entry entry;
            entry.handle      = handle;
            entry.user        = user;
            entry.owner_id    = owner_id;
            entry.reservation = reservation;

            try
            {
                if (entries.Add(entry) < 0)
                {
                    ++stats.rejected_capacity;
                    return LifecycleAccept::RejectedCapacity;
                }
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return LifecycleAccept::RejectedCapacity;
            }

            Entry &added = entries[entries.GetCount() - 1];
            added.closing = true;

            if (!MarkClosingRef(handle))
            {
                RollbackProvisionalLocked(entries.GetCount() - 1);
                ++stats.rejected_capacity;
                return LifecycleAccept::RejectedCapacity;
            }

            const ResourceDependencyGraph::ClosingClaim claim = TryClaimClosing(added);

            if (claim != ResourceDependencyGraph::ClosingClaim::Accepted)
            {
                // 受理失败不改变任何状态：记录与快照都撤回，孤儿凭据仍归调用方。
                RollbackProvisionalLocked(entries.GetCount() - 1);

                switch (claim)
                {
                    case ResourceDependencyGraph::ClosingClaim::AlreadyClosing:
                        return LifecycleAccept::RejectedClosing;
                    case ResourceDependencyGraph::ClosingClaim::Capacity:
                        ++stats.rejected_capacity;
                        return LifecycleAccept::RejectedCapacity;
                    case ResourceDependencyGraph::ClosingClaim::Stale:
                        return LifecycleAccept::RejectedStale;
                    case ResourceDependencyGraph::ClosingClaim::Invalid:
                        return LifecycleAccept::RejectedInvalid;
                    default:
                        return LifecycleAccept::RejectedUnavailable;
                }
            }

            ++stats.accepted;
            SyncStatsLocked();
            return LifecycleAccept::Accepted;
        }

        // ── 查询 ─────────────────────────────────────────────────────────

        /// 该身份是否已有受理的退休意图（最后一份归还只推进这种身份）。
        bool IsRetireRequested(const Handle handle) const noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            const int index = FindLocked(handle);
            return index >= 0 && entries[index].closing;
        }

        /// 与 `IsRetireRequested` 同义（字体外观沿用旧名）。
        bool IsClosing(const Handle handle) const noexcept { return IsRetireRequested(handle); }

        /// 是否允许为该身份发行新份额：必须有记录且尚未受理退休。
        bool CanAcquireShare(const Handle handle) const noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            const int index = FindLocked(handle);
            return index >= 0 && !entries[index].closing;
        }

        bool IsRegistered(const Handle handle) const noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            return FindLocked(handle) >= 0;
        }

        bool PendingContextMatches(const Handle handle, const void *user,
                                   const uint64 owner_id = 0) const noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            const int index = FindLocked(handle);

            if (index < 0 || entries[index].user != user)
                return false;

            // 已绑定明确 owner 的记录不能被另一个 owner 冒名承接。
            if (entries[index].owner_id != 0 && owner_id != 0 &&
                entries[index].owner_id != owner_id)
                return false;

            return true;
        }

        uint32 PendingCount() const noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            uint32 count = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].closing)
                    ++count;

            return count;
        }

        uint32 LiveCount() const noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            uint32 closing = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
                if (entries[i].closing)
                    ++closing;

            return static_cast<uint32>(entries.GetCount()) - closing;
        }

        uint32 RecordCount() const noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            return static_cast<uint32>(entries.GetCount());
        }

        /// 记录是否已全部收敛（关闭对账用）。份额与依赖不在其中。
        bool IsClean() const noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            return entries.IsEmpty();
        }

        bool SetCapacityLimitForTesting(const uint32 limit) noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            if (limit < static_cast<uint32>(entries.GetCount()))
                return false;

            capacity_limit         = limit;
            capacity_limit_enabled = true;
            return true;
        }

        /// 独立清除测试硬预算；与显式 `SetCapacityLimitForTesting(0)` 区分。
        void ClearCapacityLimitForTesting() noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            capacity_limit         = kDefaultCapacity;
            capacity_limit_enabled = false;
        }

        bool HasCapacityLimit() const noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            return capacity_limit_enabled;
        }

        uint32 CapacityLimit() const noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            return capacity_limit_enabled ? capacity_limit : 0;
        }

        /// 测试注入：在记录/闭入预配入口模拟本次预配失败（保持到显式清除）。
        void SetPreallocationFailureForTesting(const bool record_growth,
                                               const bool closing_growth) noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            inject_record_growth_failure  = record_growth;
            inject_closing_growth_failure = closing_growth;
        }

        LifecycleStats GetCoreStats() const noexcept
        {
            hgl::MutexLock guard(&entries_lock);
            SyncStatsLocked();
            return stats;
        }

        /// 关闭期：把所有仍为 Live 的记录转为 Closing。返回本次转换条数。
        uint32 BeginClose() noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            uint32 marked = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (entries[i].closing)
                    continue;

                entries[i].closing = true;
                MarkClosingRef(entries[i].handle);
                TryClaimClosing(entries[i]);
                ++marked;
            }

            stats.close_marks += marked;
            SyncStatsLocked();
            return marked;
        }

        /**
         * 诊断/巡查：列举记录。
         *
         * 遍历与快照在 entries_lock 内完成，回调在锁**外**执行（访问者回调本簿
         * 也不会自锁）。快照分配失败 ⇒ 本次巡查放弃（巡查不是责任路径）。
         */
        template<typename Visitor>
        void Visit(Visitor &&fn) const noexcept
        {
            struct Item
            {
                Handle handle;
                bool   closing;
            };

            ValueArray<Item> snapshot;

            {
                hgl::MutexLock guard(&entries_lock);

                try
                {
                    snapshot.Reserve(entries.GetCount());

                    for (int i = 0; i < entries.GetCount(); ++i)
                    {
                        Item item;
                        item.handle  = entries[i].handle;
                        item.closing = entries[i].closing;
                        snapshot.Add(item);
                    }
                }
                catch (...)
                {
                    return;
                }
            }

            for (int i = 0; i < snapshot.GetCount(); ++i)
                fn(snapshot[i].handle, snapshot[i].closing);
        }

        // ── 泵动 ─────────────────────────────────────────────────────────

        /**
         * 推进一轮：关闭票据 → 份额 → 依赖者 → 执行器 → 撤销闭入 → 移除。
         *
         * 关闭票据必须先于份额判定：受理即关闭新依赖，否则「仍有份额」的窗口里
         * 还能挂上新依赖者，退休永远收敛不了。
         */
        LifecycleReport Pump(const Driver &driver)
        {
            LifecycleReport report;

            {
                hgl::MutexLock guard(&entries_lock);
                report.records_before = static_cast<uint32>(entries.GetCount());
            }

            ++stats.pump_rounds;
            stats.waiting_dependents = 0;
            stats.waiting_evidence   = 0;
            stats.waiting_unknown    = 0;

            if (!driver.execute)
            {
                report.waiting_unknown = PendingCount();
                report.records_after   = RecordCount();
                CommitPumpStats(report);
                return report;
            }

            ResourceDependencyGraph *const live_graph = ResolveGraph();

            const int count = RecordCount();

            // 倒序：删除当前项不影响尚未处理的项。每轮只取一份拷贝，回写/删除
            // 都按句柄在锁内重新定位；绝不在持锁时调用执行器。
            for (int i = count - 1; i >= 0; --i)
            {
                Entry entry;

                {
                    hgl::MutexLock guard(&entries_lock);

                    if (i >= entries.GetCount() || !entries[i].closing)
                        continue;

                    entry = entries[i];
                }

                ++report.closing;

                if (!entry.closing_claimed)
                {
                    ResourceDependencyGraph::ClosingClaim claim;

                    {
                        hgl::MutexLock guard(&entries_lock);

                        const int index = FindLocked(entry.handle);

                        if (index < 0 || !entries[index].closing)
                            continue;

                        claim = TryClaimClosing(entries[index]);
                        entry = entries[index];
                    }

                    switch (claim)
                    {
                        case ResourceDependencyGraph::ClosingClaim::Accepted:
                            break;

                        case ResourceDependencyGraph::ClosingClaim::Stale:
                            // 身份已被权威证明死亡：没有后续责任可履行。
                            RemoveByHandle(entry.handle);
                            ++report.stale;
                            continue;

                        default:
                            ++report.waiting_unknown;
                            continue;
                    }
                }

                const uint32 shares = driver.live_shares
                                        ? driver.live_shares(driver.owner, entry.handle)
                                        : 0;

                if (shares != 0)
                {
                    ++report.waiting_shares;
                    continue;
                }

                // 已给出终态的记录不再重复做依赖判定（执行器已证明结果）。
                LifecycleExecute result = entry.terminal;

                if (result == LifecycleExecute::Waiting)
                {
                    UnloadAdmission dependent_state = UnloadAdmission::InvalidTarget;
                    const ResourceDependencyGraph::DependencySet snapshot =
                        admission.PrepareSet(ResourceRef::Of(entry.handle), dependent_state);

                    if (!snapshot.valid)
                    {
                        ++report.waiting_unknown;
                        continue;
                    }

                    if (snapshot.count != 0)
                    {
                        ++report.waiting_dependencies;
                        continue;
                    }

                    result = driver.execute(driver.owner, entry.handle, entry.user);

                    // 回写终态（仅终态；Waiting 不写，保持下轮重新判定）。
                    if (result != LifecycleExecute::Waiting)
                    {
                        hgl::MutexLock guard(&entries_lock);
                        const int index = FindLocked(entry.handle);

                        if (index >= 0)
                            entries[index].terminal = result;
                    }
                }

                switch (result)
                {
                    case LifecycleExecute::Retired:
                        if (!FinishClosing(live_graph, entry))
                        {
                            // 图关闭票据未撤销 ⇒ 记录不能丢，否则准入永久关闭。
                            ++report.waiting_unknown;
                            continue;
                        }

                        RemoveByHandle(entry.handle);
                        ++report.retired;
                        break;

                    case LifecycleExecute::Stale:
                        if (!FinishClosing(live_graph, entry))
                        {
                            ++report.waiting_unknown;
                            continue;
                        }

                        RemoveByHandle(entry.handle);
                        ++report.stale;
                        break;

                    default:
                        ++report.waiting_evidence;
                        break;
                }
            }

            report.records_after = RecordCount();
            CommitPumpStats(report);
            return report;
        }

        /// 把本轮归因并入累计统计：报告与统计必须同口径，并在同一锁内合并。
        void CommitPumpStats(const LifecycleReport &report) const noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            stats.retired             += report.retired;
            stats.stale_removed       += report.stale;
            stats.waited_shares       += report.waiting_shares;
            stats.waited_dependencies += report.waiting_dependencies;
            stats.waited_unknown      += report.waiting_unknown;
            stats.waited_evidence     += report.waiting_evidence;

            stats.waiting_dependents = report.waiting_dependencies;
            stats.waiting_evidence   = report.waiting_evidence;
            stats.waiting_unknown    = report.waiting_unknown;

            SyncStatsLocked();
        }

        /**
         * 关闭期清账：只移除权威证明身份失效或域已关闭的记录。
         * 在世与无法判定的身份及其准入关闭仍保留（fail-closed）。
         *
         * 域/权威查询在 `entries_lock` **外**执行：先取快照，再逐条判定与移除，
         * 避免持锁调用域注册表。
         */
        uint32 Clear() noexcept
        {
            struct Candidate
            {
                Handle handle;
                uint64 serial;
            };

            ValueArray<Candidate> snapshot;

            {
                hgl::MutexLock guard(&entries_lock);

                try
                {
                    snapshot.Reserve(entries.GetCount());

                    for (int i = 0; i < entries.GetCount(); ++i)
                    {
                        Candidate item;
                        item.handle = entries[i].handle;
                        item.serial = entries[i].closing_serial;
                        snapshot.Add(item);
                    }
                }
                catch (...)
                {
                    return 0;
                }
            }

            ResourceDependencyGraph *const live_graph = ResolveGraph();

            uint32 removed = 0;

            for (int i = 0; i < snapshot.GetCount(); ++i)
            {
                const Handle handle = snapshot[i].handle;

                ResourceDomainInfo domain;

                if (!GetResourceDomainRegistry().Query(handle.Domain(), domain))
                    continue;

                bool stale = domain.state == ResourceDomainState::Closed;

                if (domain.state == ResourceDomainState::Alive)
                {
                    const SharedPtr<ResourceAuthority> authority =
                        GetResourceAuthorityDirectory().Find(handle.Domain());

                    stale = authority && !authority->IsLiveRaw(handle.LowWord(), handle.HighWord());
                }

                if (!stale || !live_graph ||
                    !live_graph->FinishClosing(ResourceRef::Of(handle), snapshot[i].serial))
                    continue;

                if (!RemoveByHandle(handle))
                    continue;

                ++stats.stale_removed;
                ++removed;
            }

            return removed;
        }

    private:

        bool RemoveByHandle(const Handle handle) noexcept
        {
            hgl::MutexLock guard(&entries_lock);

            const int index = FindLocked(handle);

            if (index < 0)
                return false;

            RemoveLocked(index);
            SyncStatsLocked();
            return true;
        }
    };
}//namespace hgl
