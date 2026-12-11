#pragma once

/**
 * ResourceRetireBook —— 可靠待退休请求（阶段 B03）。
 *
 * 解决的问题：现有退休路径在「仍有依赖者 / 借用 / 证据不足」时只能拒绝，拒绝之后
 * 没有任何人继续负责那条请求；调用方把拒绝当成失败后，资源要么永久泄漏，要么被
 * 提前复用。本类把「请求受理」与「物理释放」拆开：
 *
 *   受理 = 记录已可靠保存 + 该身份进入 Closing（禁止新持有者与新依赖）
 *   释放 = 执行器在依赖解除且证据到位后恰好成功一次
 *
 * 关键语义：
 *   · 受理后即使仍有依赖者/借用，记录也保留；`Pump` 自动重试，不要求业务方重试。
 *   · 既有依赖者仍可完成工作并归还：本类**不失效身份、不摘载荷、不关闭槽位**，
 *     只在执行器成功时把身份交给管理器既有的退休路径。
 *   · 记录只存句柄与调用方上下文，**不存 GPU 提交 token**：token 由执行时刻的
 *     真实提交派发，绝不复用事后组装或过期的凭据。
 *   · 容量不足/无效身份 ⇒ 受理失败，不改变任何状态，所有权仍在调用方。
 *   · 重复受理同一身份幂等（`AlreadyPending`），不会执行两次。
 *   · 句柄带代际：旧请求不会误命中同槽新资源；执行器必须以 `RejectedStale` 报告
 *     身份已消亡，本类据此移除记录而不计执行成功。
 *
 * 与现有组件的关系：
 *   · 依赖判定复用 `ResourceUnloadAdmission` 的身份级快照（条数 + 指纹）；
 *   · 执行器通常是管理器的 `RetireXXX(handle, token, reason)`；token 由执行器在
 *     泵动当帧取得，本类不介入证据链；
 *   · 新依赖准入由依赖图按身份和本簿票据拦截；新持有者/借用仍须由管理器接线。
 *
 * 线程契约：与 `ResourceControlStore` 一致，只在拥有者线程调用（单写者）。
 * 本类不加锁；跨线程只允许投递请求，由拥有者线程执行受理与泵动。
 * 寿命契约：信标只能证明图**此刻尚未析构**（顺序关系），它不钉住图。
 * 因此图的生命周期必须长于簿与准入对象，销毁图前必须先停止调用并等待使用者
 * 退出；并发销毁图属于契约违背，不能靠本类检测。`ResourceUnloadAdmission`
 * 同样持有信标，图的顺序析构会让它的全部入口 fail-closed。
 *
 * 容量：默认 1024 条。容量满 ⇒ `RejectedCapacity`，不产生半条记录。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceOrphanLedger.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/Smart.h>

namespace hgl
{
    /// 受理结论。
    enum class RetireAcceptStatus : uint8
    {
        Accepted = 0,        ///< 已受理：记录已保存，身份进入 Closing
        AlreadyPending,      ///< 幂等：同一身份已在待退休记录中
        ContextConflict,     ///< 同一身份已由不同 `user`/owner 受理：未修改任何状态
        RejectedInvalid,     ///< 句柄结构无效：未受理
        RejectedCapacity,    ///< 容量不足或扩容失败：未受理，状态不变
        RejectedUnavailable, ///< 依赖图或权威不可用
        RejectedStale,       ///< 身份已失效或种类错误
        RejectedClosing,     ///< 已由其他退休簿关闭准入
    };

    /// 执行器对一条待退休记录的处理结论。
    enum class RetireExecuteStatus : uint8
    {
        Retired = 0,         ///< 已由管理器受理并完成逻辑退休（物理回收可由其既有路径继续）
        Waiting = 1,         ///< 仍缺证据（借用/提交/IO）：保留记录，下次继续
        RejectedStale = 2,   ///< 身份已消亡（代际失效/已由别处退休）：移除记录，不计执行成功
    };

    inline const char * GetRetireAcceptStatusName(const RetireAcceptStatus status) noexcept
    {
        switch (status)
        {
            case RetireAcceptStatus::Accepted:        return "Accepted";
            case RetireAcceptStatus::AlreadyPending:  return "AlreadyPending";
            case RetireAcceptStatus::ContextConflict: return "ContextConflict";
            case RetireAcceptStatus::RejectedInvalid: return "RejectedInvalid";
            case RetireAcceptStatus::RejectedCapacity:return "RejectedCapacity";
            case RetireAcceptStatus::RejectedUnavailable:return "RejectedUnavailable";
            case RetireAcceptStatus::RejectedStale:   return "RejectedStale";
            case RetireAcceptStatus::RejectedClosing: return "RejectedClosing";
        }
        return "Unknown";
    }

    inline const char * GetRetireExecuteStatusName(const RetireExecuteStatus status) noexcept
    {
        switch (status)
        {
            case RetireExecuteStatus::Retired:       return "Retired";
            case RetireExecuteStatus::Waiting:       return "Waiting";
            case RetireExecuteStatus::RejectedStale: return "RejectedStale";
        }
        return "Unknown";
    }

    /// 单条泵动结果（供诊断）。
    enum class RetireAdvanceStatus : uint8
    {
        WaitingDependents = 0,   ///< 仍有依赖者/租约
        WaitingEvidence,         ///< 依赖已清，执行器仍缺证据
        Retired,                 ///< 本次恰好执行一次
        RejectedStale,           ///< 身份已消亡，记录已移除
    };

    /**
     * 待退休记录簿。
     *
     * 执行器用函数指针 + `void *` 上下文：不引入 `std::function`，也不把管理器
     * 类型固化进基础组件。执行器必须在当前帧取得真实凭据，并显式返回
     * `Retired / Waiting / RejectedStale`，不能用布尔值压平“仍缺证据”。
     */
    template<typename Tag>
    class ResourceRetireBook
    {
    public:

        using Handle      = ResourceHandle<Tag>;
        using ExecuteFn   = RetireExecuteStatus (*)(void *owner, Handle handle, void *user);

        static constexpr uint32 kDefaultCapacity = 1024;

        struct Stats
        {
            uint32 pending            = 0;   ///< 当前待退休记录数
            uint32 peak_pending       = 0;
            uint32 waiting_dependents = 0;   ///< 最近一次泵动中因依赖阻塞的记录数
            uint32 waiting_evidence   = 0;   ///< 最近一次泵动中因证据不足保留的记录数
            uint32 waiting_unknown    = 0;   ///< 无法判定依赖（未绑定图/快照失效）而保留的记录数
            uint64 accepted           = 0;
            uint64 already_pending    = 0;
            uint64 context_conflicts  = 0;   ///< 同一身份不同 user/owner 的冲突次数
            uint64 rejected_invalid   = 0;
            uint64 rejected_capacity  = 0;
            uint64 executed           = 0;
            uint64 stale_removed      = 0;
            uint64 pump_rounds        = 0;
        };

        struct Record
        {
            Handle handle;
            void  *user = nullptr;
        };

    private:

        struct Entry
        {
            Handle handle;
            void  *user = nullptr;
            uint64 closing_serial = 0;
            /// 受理该请求的份额注册表实例：簿先于请求消亡时据此把责任转回台账。
            uint64 owner_id = 0;
            /// 该记录持有台账责任容量凭据（由份额注册表随责任转入）。
            /// 退休/失效时归还；簿先消亡时由 `Record` 消费。
            OrphanReservation reservation = 0;
            RetireExecuteStatus terminal = RetireExecuteStatus::Waiting;

            bool HoldsReservation() const noexcept { return reservation != 0; }
        };

        ValueArray<Entry> records;
        ResourceUnloadAdmission admission;
        ResourceDependencyGraph *graph = nullptr;

        /**
         * 图寿命信标（与租约同一口径）。图析构时把信标内的指针置空，于是本簿在
         * 「图先亡」时能判定并跳过解引用，而不是直接访问已释放对象。
         *
         * 为空 = 绑定图时信标分配失败，**无法证明**图是否仍在世：此时解构不清理，
         * 准入关闭保留（fail-closed），由管理器在销毁簿前显式推进并对账。
         */
        SharedPtr<ResourceDependencyGraphCookie> lifetime;

        uint32 capacity_limit = kDefaultCapacity;
        uint32 peak_pending   = 0;
        uint64 bound_domain   = 0;

        mutable Stats stats;

        /**
         * 解析仍可安全解引用的图。
         *
         * **只有信标能证明图仍在世**。没有信标（绑定期创建失败）⇒ 返回 nullptr：
         * 此时裸指针可能已经悬空，任何解引用都是在赌博。调用方按「无法证明」处理，
         * 保守保留责任（fail-closed），而不是继续用未经验证的地址。
         */
        ResourceDependencyGraph *ResolveGraph() const noexcept
        {
            return lifetime ? lifetime->graph : nullptr;
        }

        /// 只有信标能证明图仍在世（解构路径用：无信标一律不清理）。
        bool GraphProvenAlive() const noexcept
        {
            return lifetime && lifetime->graph != nullptr;
        }

        int FindRecord(const Handle handle) const noexcept
        {
            for (int i = 0; i < records.GetCount(); ++i)
            {
                if (records[i].handle == handle)
                    return i;
            }

            return -1;
        }

        /// 记录被真正移除时归还它持有的台账容量预留（恰好一次）。
        void ReleaseRecordReservation(Entry &entry) noexcept
        {
            if (entry.reservation == 0)
                return;

            const OrphanReservation reservation = entry.reservation;
            entry.reservation = 0;
            ResourceHolderOrphanLedger<Tag>::Instance().ReleaseReservation(reservation);
        }

    public:

        ResourceRetireBook() = default;
        ResourceRetireBook(const ResourceRetireBook &) = delete;
        ResourceRetireBook &operator=(const ResourceRetireBook &) = delete;

        /**
         * 析构时释放「已可证明无需再等」的准入关闭：身份已失效或域已关闭的记录
         * 不再是任何人的责任，留着只会让图永久拒绝这些身份的新依赖。
         *
         * 仍在世的身份属于**责任丢失**（簿先于请求消亡），保持准入关闭是 fail-closed
         * 的正确结果；管理器须在销毁簿之前把请求推进完，并用图统计对账。
         *
         * **图先于簿析构**时不能解引用图（那是 UAF）；此时只能保留准入关闭。
         * 因此只有在信标证明图仍在世时才清理；无信标也按「无法证明」处理。
         */
        ~ResourceRetireBook()
        {
            if (GraphProvenAlive())
                Clear();

            // 仍有未完成记录：责任不能随簿一起消失。此时身份可能仍然存活、图也
            // 可能先亡，因此不假装「已无责任」，而是按受理时的 owner 转回持久
            // 台账，由宿主收尾逐条报告。这样「槽位标记已交接」不再依赖布尔位
            // 的运气 —— 簿消亡时责任有确定去处。
            //
            // 只有经份额注册表受理（`owner_id != 0`）的记录才是「谁欠一份归还」；
            // 直接调用 `Request()` 的使用方没有份额责任，转回台账只会制造假阳性。
            for (int i = 0; i < records.GetCount(); ++i)
            {
                if (records[i].owner_id != 0)
                    ResourceHolderOrphanLedger<Tag>::Instance().Record(
                        records[i].owner_id, records[i].handle, 0, 0,
                        records[i].reservation);
                else if (records[i].reservation != 0)
                    // owner 为零表示没有份额注册表承接：这条记录消亡即责任结束，
                    // 但容量凭据仍必须归还，不能让台账虚占一份预留。
                    ResourceHolderOrphanLedger<Tag>::Instance().ReleaseReservation(
                        records[i].reservation);
            }
        }

        /// 绑定依赖图；未绑定或无法取得寿命信标时不能受理退休请求。
        explicit ResourceRetireBook(ResourceDependencyGraph &graph)
        {
            Bind(graph);
        }

        /**
         * 绑定依赖图。
         *
         * 绑定必须同时取得寿命信标：没有信标就无法证明图仍在世，析构与泵动都可能
         * 解引用已释放的图。信标创建失败 ⇒ 返回 false 且**不改动任何已有绑定**，
         * 于是 `Request`/`Pump`/`Clear` 全部按「无法证明」保守拒绝。
         */
        bool Bind(ResourceDependencyGraph &dependency_graph) noexcept
        {
            if (graph && graph != &dependency_graph)
                return false;

            SharedPtr<ResourceDependencyGraphCookie> shared =
                dependency_graph.ShareLifetime();

            if (!shared)
                return false;

            // 准入查询也要能证明图在世；它的信标分配失败同样按「无法证明」拒绝绑定。
            if (!admission.Bind(dependency_graph))
                return false;

            graph    = &dependency_graph;
            lifetime = shared;
            return true;
        }

        /// 是否已取得可证明图在世（或已亡）的寿命信标。
        bool HasLifetimeProof() const noexcept { return lifetime.valid(); }

        /// 可选地绑定唯一管理域；非空簿不能改变域，绑定不可撤销。
        bool BindDomain(const uint64 domain) noexcept
        {
            if (domain == 0 || (bound_domain != 0 && bound_domain != domain))
                return false;
            if (bound_domain == 0 && !records.IsEmpty())
                return false;
            bound_domain = domain;
            return true;
        }

        uint64 BoundDomain() const noexcept { return bound_domain; }

        /**
         * 受理一条退休请求。
         *
         * 成功受理后图内拒绝新依赖；管理器仍须拒绝新份额/借用。已存在的依赖者
         * 可以继续工作并归还。受理不等于身份失效，也不等于释放。
         *
         * `reservation` 表示调用方随责任一起转入一份台账容量凭据；簿在记录
         * 被真正移除时归还它，簿先析构时由 `Record` 消费。重复受理时若已有
         * 记录持有**不同**凭据，说明同一责任出现两个承接者——按冲突处理，
         * 不静默丢弃任何一份。
         */
        RetireAcceptStatus Request(const Handle handle, void *user = nullptr,
                                   const uint64 owner_id = 0,
                                   const OrphanReservation reservation = 0)
        {
            if (!handle.IsValid() || (bound_domain != 0 && handle.Domain() != bound_domain))
            {
                ++stats.rejected_invalid;
                return RetireAcceptStatus::RejectedInvalid;
            }

            if (FindRecord(handle) >= 0)
            {
                Entry &existing = records[FindRecord(handle)];

                ++stats.already_pending;

                // 事务式接管：先判定，再（必要时）绑定。冲突时任何字段都不改，
                // 否则「返回 ContextConflict」却已经写坏 owner，责任归属就错了。
                if (existing.user != user)
                {
                    ++stats.context_conflicts;
                    return RetireAcceptStatus::ContextConflict;
                }

                if (existing.owner_id != 0 && owner_id != 0 && existing.owner_id != owner_id)
                {
                    ++stats.context_conflicts;
                    return RetireAcceptStatus::ContextConflict;
                }

                // 凭据冲突必须在绑定 owner 之前判定：冲突路径不得留下任何
                // 字段修改（包括把零 owner 写成新 owner）。
                if (reservation != 0 && existing.reservation != 0 &&
                    existing.reservation != reservation)
                {
                    // 同一责任被两份不同凭据承接：调用方必须保留自己那份责任，
                    // 而不是把它当成已交接。
                    ++stats.context_conflicts;
                    return RetireAcceptStatus::ContextConflict;
                }

                if (existing.owner_id == 0 && owner_id != 0)
                    existing.owner_id = owner_id;

                if (reservation != 0 && existing.reservation == 0)
                    existing.reservation = reservation;

                return RetireAcceptStatus::AlreadyPending;
            }

            ResourceDependencyGraph *const live_graph = ResolveGraph();
            if (!live_graph)
                return RetireAcceptStatus::RejectedUnavailable;

            if (static_cast<uint32>(records.GetCount()) >= capacity_limit)
            {
                ++stats.rejected_capacity;
                return RetireAcceptStatus::RejectedCapacity;
            }

            // 容量预留发生在任何状态变更之前。
            try
            {
                records.Reserve(records.GetCount() + 1);
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return RetireAcceptStatus::RejectedCapacity;
            }

            Entry entry;
            entry.handle   = handle;
            entry.user     = user;
            entry.owner_id = owner_id;
            entry.reservation = reservation;

            try
            {
                if (records.Add(entry) < 0)
                {
                    ++stats.rejected_capacity;
                    return RetireAcceptStatus::RejectedCapacity;
                }
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return RetireAcceptStatus::RejectedCapacity;
            }

            uint64 closing_serial = 0;
            const ResourceDependencyGraph::ClosingClaim claim =
                live_graph->ClaimClosing(ResourceRef::Of(handle), closing_serial);
            if (claim != ResourceDependencyGraph::ClosingClaim::Accepted)
            {
                records.Delete(records.GetCount() - 1, 1);
                switch (claim)
                {
                    case ResourceDependencyGraph::ClosingClaim::AlreadyClosing:
                        return RetireAcceptStatus::RejectedClosing;
                    case ResourceDependencyGraph::ClosingClaim::Capacity:
                        ++stats.rejected_capacity;
                        return RetireAcceptStatus::RejectedCapacity;
                    case ResourceDependencyGraph::ClosingClaim::Stale:
                        return RetireAcceptStatus::RejectedStale;
                    case ResourceDependencyGraph::ClosingClaim::Invalid:
                        return RetireAcceptStatus::RejectedInvalid;
                    case ResourceDependencyGraph::ClosingClaim::AuthorityUnavailable:
                    case ResourceDependencyGraph::ClosingClaim::EvidenceUnavailable:
                    case ResourceDependencyGraph::ClosingClaim::Closed:
                        return RetireAcceptStatus::RejectedUnavailable;
                    case ResourceDependencyGraph::ClosingClaim::Accepted:
                        break;
                }
                return RetireAcceptStatus::RejectedUnavailable;
            }
            records[records.GetCount() - 1].closing_serial = closing_serial;

            ++stats.accepted;

            if (static_cast<uint32>(records.GetCount()) > peak_pending)
                peak_pending = static_cast<uint32>(records.GetCount());

            return RetireAcceptStatus::Accepted;
        }

        /// 该身份是否已受理退休（新持有者/新依赖必须被拒绝）。
        bool IsClosing(const Handle handle) const noexcept { return FindRecord(handle) >= 0; }

        bool PendingContextMatches(const Handle handle, const void *user,
                                   const uint64 owner_id = 0) const noexcept
        {
            const int index = FindRecord(handle);

            if (index < 0 || records[index].user != user)
                return false;

            // 已绑定了明确 owner 的记录不能被另一个 owner 冒名承接；owner 为零
            // 表示「由直接调用 Request 的使用方受理」，此时允许份额注册表接管。
            if (records[index].owner_id != 0 && owner_id != 0 &&
                records[index].owner_id != owner_id)
                return false;

            return true;
        }

        uint32 PendingCount() const noexcept { return static_cast<uint32>(records.GetCount()); }

        const ValueArray<Entry> *GetRecords() const noexcept { return &records; }

        /**
         * 泵动全部待退休记录（每条最多处理一次）。
         *
         * 顺序：
         *   ① 依赖身份级快照（条数 + 指纹）：仍有依赖者 ⇒ 保留，计 `WaitingDependents`；
         *   ② 调用执行器取得完成证据并尝试退休；
         *   ③ 终态报告后复核身份失效；无法证明时保留记录且不重复调用执行器。
         *
         * 倒序遍历：删除当前项不影响尚未处理的项。
         * @return 本次真正执行成功的条数
         */
        uint32 Pump(void *owner, ExecuteFn execute)
        {
            ++stats.pump_rounds;

            stats.waiting_dependents = 0;
            stats.waiting_evidence   = 0;
            stats.waiting_unknown    = 0;

            if (!execute)
                return 0;

            // 图已析构 ⇒ 无法判定依赖与撤销准入，必须保留记录（执行会造成
            // 无证据释放）。信标为空时无法证明图已亡，沿用绑定时指针。
            ResourceDependencyGraph *const live_graph = ResolveGraph();
            if (!live_graph)
            {
                stats.waiting_unknown += static_cast<uint32>(records.GetCount());
                return 0;
            }

            uint32 retired = 0;

            for (int i = records.GetCount() - 1; i >= 0; --i)
            {
                const Handle handle = records[i].handle;
                void *const user    = records[i].user;
                const uint64 closing_serial = records[i].closing_serial;

                RetireExecuteStatus result = records[i].terminal;
                if (result == RetireExecuteStatus::Waiting)
                {
                    // 依赖判定：身份级快照，能识别等量替换。
                    UnloadAdmission dependent_state = UnloadAdmission::InvalidTarget;
                    const ResourceDependencyGraph::DependencySet snapshot =
                        admission.PrepareSet(ResourceRef::Of(handle), dependent_state);

                    if (!snapshot.valid)
                    {
                        ++stats.waiting_unknown;
                        continue;
                    }

                    if (snapshot.count != 0)
                    {
                        ++stats.waiting_dependents;
                        continue;
                    }

                    result = execute(owner, handle, user);
                    records[i].terminal = result;
                }

                switch (result)
                {
                    case RetireExecuteStatus::Retired:
                        if (!live_graph->FinishClosing(ResourceRef::Of(handle), closing_serial))
                        {
                            ++stats.waiting_unknown;
                            break;
                        }
                        ReleaseRecordReservation(records[i]);
                        records.Delete(i, 1);
                        ++retired;
                        ++stats.executed;
                        break;

                    case RetireExecuteStatus::RejectedStale:
                        if (!live_graph->FinishClosing(ResourceRef::Of(handle), closing_serial))
                        {
                            ++stats.waiting_unknown;
                            break;
                        }
                        ReleaseRecordReservation(records[i]);
                        records.Delete(i, 1);
                        ++stats.stale_removed;
                        break;

                    case RetireExecuteStatus::Waiting:
                        ++stats.waiting_evidence;
                        break;
                }
            }

            return retired;
        }

        /**
         * 关闭期清账：只移除权威证明身份失效或域已关闭的记录。
         * 返回移除数量；在世和无法判定的身份及其准入关闭仍保留。
         */
        uint32 Clear() noexcept
        {
            uint32 removed = 0;
            ResourceDependencyGraph *const live_graph = ResolveGraph();

            for (int i = records.GetCount() - 1; i >= 0; --i)
            {
                const Handle handle = records[i].handle;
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
                    !live_graph->FinishClosing(ResourceRef::Of(handle), records[i].closing_serial))
                    continue;

                ReleaseRecordReservation(records[i]);
                records.Delete(i, 1);
                ++stats.stale_removed;
                ++removed;
            }
            return removed;
        }

        bool SetCapacityLimitForTesting(const uint32 limit) noexcept
        {
            if (limit < static_cast<uint32>(records.GetCount()))
                return false;

            capacity_limit = limit;
            return true;
        }

        uint32 CapacityLimit() const noexcept { return capacity_limit; }

        Stats GetStats() const noexcept
        {
            Stats snapshot = stats;
            snapshot.pending      = static_cast<uint32>(records.GetCount());
            snapshot.peak_pending = peak_pending;
            return snapshot;
        }
    };//class ResourceRetireBook
}//namespace hgl
