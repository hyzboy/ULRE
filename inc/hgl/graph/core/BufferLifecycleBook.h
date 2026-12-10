#pragma once

/**
 * BufferLifecycleBook —— Buffer 托管生命周期的**唯一退休意图权威**（B1/B2/B3/B6）。
 *
 * 解决的三处缺口：
 *   1. 通用 `Release(BufferOwner*)` 与关闭直达路径绕过份额门；
 *   2. 仍有份额时释放请求被丢弃，最后一份归还后没有任何人再负责该身份；
 *   3. 退休请求的保存依赖析构时刻的临时分配，容量/图票据失败即责任丢失。
 *
 * 因此本类把「请求」与「销毁」分开，并且**容量在发布前预留、记录在交付前建立**：
 *
 *   · `Reserve()` 在任何登记之前预留容量，`Register(handle)` 紧贴提交完成、在句柄
 *     交付给调用方之前建立记录（失败 ⇒ 当场回滚，不交付）；
 *   · `RequestRetirement()` 只改状态，不再分配 —— 业务对象析构时不可能因满表而丢责任；
 *   · 受理（Closing）立即阻止新份额；已有消费者的份额仍可完成并归还；
 *   · `Pump()` 依次检查份额、图关闭票据、依赖者，再调用执行器；
 *   · 执行器返回 `Retired` 才失效身份并移除记录；`Waiting` 保留责任；
 *   · 身份已被别处证明死亡（`Stale`）同样移除，不重复销毁。
 *
 * 本类**不拥有载荷、不销毁载荷**：物理销毁仍只由 `ResourceRetirementRing` 的
 * 唯一授权表执行。本类也不保存 GPU 提交 token —— 执行器必须在泵动当帧取得真实
 * 凭据或设备级静默证明，`BufferLifecycleBook` 不介入证据链。
 *
 * 线程契约：与 `ResourceHolderRegistry` / `ResourceRetireBook` 一致，只在拥有者
 * 线程调用（单写者）。跨线程只允许投递请求，由拥有者线程受理与泵动。
 *
 * 寿命契约：依赖图必须比本类活得久；`Bind` 取得的信标只证明图「此刻尚未析构」。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/type/Smart.h>`。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/Smart.h>
#include <hgl/sync/Mutex.h>

namespace hgl::graph
{
    /// 退休请求的受理结论。`Accepted` 不等于身份失效，更不等于物理销毁。
    enum class BufferLifecycleAccept : uint8
    {
        Accepted = 0,           ///< 已受理：身份仍有效，拒绝新份额，等待份额/依赖/证据收敛
        AlreadyAccepted,        ///< 幂等：同一身份已在 Closing
        RejectedInvalid,        ///< 句柄或域无效：未做任何事
        RejectedUnregistered,   ///< 未在发布前登记：不属于本协调器；责任仍在调用方
        RejectedWrongDomain,    ///< 域不匹配：不得跨域受理
        RejectedCapacity,       ///< 记录预留失败：未做任何事
        RejectedDuplicate,      ///< 同一身份重复登记（旧身份不应重新发布）
    };

    inline const char *GetBufferLifecycleAcceptName(const BufferLifecycleAccept status) noexcept
    {
        switch (status)
        {
            case BufferLifecycleAccept::Accepted:            return "Accepted";
            case BufferLifecycleAccept::AlreadyAccepted:     return "AlreadyAccepted";
            case BufferLifecycleAccept::RejectedInvalid:     return "RejectedInvalid";
            case BufferLifecycleAccept::RejectedUnregistered:return "RejectedUnregistered";
            case BufferLifecycleAccept::RejectedWrongDomain: return "RejectedWrongDomain";
            case BufferLifecycleAccept::RejectedCapacity:    return "RejectedCapacity";
            case BufferLifecycleAccept::RejectedDuplicate:   return "RejectedDuplicate";
        }
        return "Unknown";
    }

    /// 执行器对一条 Closing 记录的处理结论。
    enum class BufferLifecycleExecute : uint8
    {
        Retired = 0,   ///< 已受理并失效身份（物理回收可由退休环继续）
        Waiting = 1,   ///< 仍缺证据（GPU 完成/借用）：保留记录
        Stale   = 2,   ///< 身份已由别处证明失效：移除记录，不计执行成功
    };

    /// 执行器与份额来源。函数指针 + `void *`：不引入 `std::function`。
    struct BufferLifecycleDriver
    {
        void *owner = nullptr;

        /// 返回仍持有效份额的消费者数；0 = 可以进入退休执行。
        uint32 (*live_shares)(void *owner, ResourceHandle<BufferTag> handle) = nullptr;

        /// 在泵动当帧取得真实凭据或静默证明后尝试退休。
        BufferLifecycleExecute (*execute)(void *owner, ResourceHandle<BufferTag> handle,
                                          void *user) = nullptr;
    };

    /// 一轮泵动的归因（计数都是「本轮」）。
    struct BufferLifecycleReport
    {
        uint32 records_before       = 0;
        uint32 closing              = 0;   ///< 本轮检查的 Closing 记录数
        uint32 waiting_shares       = 0;   ///< 仍有份额
        uint32 waiting_dependencies = 0;   ///< 依赖图仍有依赖者
        uint32 waiting_unknown      = 0;   ///< 无法判定（图不可用/关闭票据失败）
        uint32 waiting_evidence     = 0;   ///< 执行器仍缺 GPU 证据
        uint32 retired              = 0;   ///< 本轮成功失效身份并移除记录
        uint32 stale                = 0;   ///< 身份已死，移除记录
        uint32 records_after        = 0;

        bool Clean() const noexcept { return records_after == 0; }
    };

    struct BufferLifecycleStats
    {
        uint64 registered          = 0;
        uint64 accepted            = 0;
        uint64 already_accepted    = 0;
        uint64 rejected            = 0;
        uint64 pumps               = 0;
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
    };

    class BufferLifecycleBook
    {
    public:

        using Handle = ResourceHandle<BufferTag>;

    private:

        struct Entry
        {
            Handle   handle;
            void *   user            = nullptr;
            bool     closing         = false;
            bool     closing_claimed = false;
            uint64   closing_serial  = 0;
        };

        ValueArray<Entry> entries;

        /**
         * 已受理身份的「闭入快照」，供依赖图探针在图的串行边界内读取。
         *
         * 探针运行在 `ResourceDependencyGraph::serial` 内，而 `entries` 只由拥有者
         * 线程改动（含扩容/搬家）。让探针直接遍历 `entries` 等于让两个线程共享同一块
         * 可变内存；这里改为只在受理/移除时同步维护一份独立快照：探针只碰
         * `closing_refs`，与 `entries` 的生命周期解耦。
         *
         * 锁序：探针路径为 `graph.serial → closing_lock`；写路径只取 `closing_lock`
         * （`TryClaimClosing` 在其之后单独取 `serial`），不存在反向嵌套。
         * 快照容量耗尽时置 `closing_overflow`，探针对任何引用都答「已闭入」——
         * 宁可拒绝新依赖，也不放过一个可能已受理的身份。
         */
        mutable hgl::Mutex      closing_lock;
        ValueArray<ResourceRef> closing_refs;
        bool                    closing_overflow = false;

        static constexpr int kClosingRefLimit = 256;

        void MarkClosingRef(const Handle handle) noexcept
        {
            hgl::MutexLock guard(&closing_lock);

            const ResourceRef ref = ResourceRef::Of(handle);

            for (int i = 0; i < closing_refs.GetCount(); ++i)
                if (closing_refs[i] == ref)
                    return;

            if (closing_refs.GetCount() >= kClosingRefLimit)
            {
                closing_overflow = true;
                return;
            }

            try
            {
                closing_refs.Add(ref);
            }
            catch (...)
            {
                closing_overflow = true;
            }
        }

        void UnmarkClosingRef(const Handle handle) noexcept
        {
            hgl::MutexLock guard(&closing_lock);

            const ResourceRef ref = ResourceRef::Of(handle);

            for (int i = closing_refs.GetCount() - 1; i >= 0; --i)
            {
                if (closing_refs[i] == ref)
                {
                    closing_refs.Delete(i, 1);
                    return;
                }
            }
        }

        ResourceUnloadAdmission admission;
        SharedPtr<ResourceDependencyGraphCookie> lifetime;

        uint64 bound_domain = 0;

        mutable BufferLifecycleStats stats;

        int Find(const Handle handle) const noexcept
        {
            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (entries[i].handle == handle)
                    return i;
            }

            return -1;
        }

        ResourceDependencyGraph *ResolveGraph() const noexcept
        {
            return lifetime ? lifetime->graph : nullptr;
        }

        bool GraphProvenAlive() const noexcept
        {
            return lifetime && lifetime->graph != nullptr;
        }

        void RemoveAt(const int index) noexcept
        {
            // 先摘闭入快照，再删记录：否则快照会留下一个已不存在的身份，
            // 让该身份换代后的新记录永远被探针判为「已闭入」。
            UnmarkClosingRef(entries[index].handle);
            entries.Delete(index, 1);
        }

        bool FinishClosing(ResourceDependencyGraph *live_graph, const Entry &entry) noexcept
        {
            return live_graph && entry.closing_claimed &&
                   live_graph->FinishClosing(ResourceRef::Of(entry.handle), entry.closing_serial);
        }

        void SyncStats() const noexcept
        {
            stats.live    = LiveCount();
            stats.pending = PendingCount();
            if (stats.live > stats.peak_live)
                stats.peak_live = stats.live;
        }

        /**
         * 依赖图闭入探针：已受理（closing）的身份立刻拒绝新依赖边。
         *
         * 不用等图关闭票据分配成功 —— 票据可能因容量/权威不可用而失败，
         * 那段窗口里「已受理」仍必须等同于「已闭入」。
         *
         * 探针在图的串行边界内被调用，因此**不得**触碰 `entries`（它由拥有者线程
         * 改动、会扩容搬家）；这里只读专门维护的 `closing_refs` 快照，并且除
         * `closing_lock` 外不做任何等待，不分配内存。
         */
        static bool ProbeClosing(void *user, const ResourceRef ref) noexcept
        {
            const BufferLifecycleBook *const self =
                static_cast<const BufferLifecycleBook *>(user);

            if (!self || !ref.IsValid())
                return false;

            hgl::MutexLock guard(&self->closing_lock);

            if (self->closing_overflow)
                return true;

            for (int i = 0; i < self->closing_refs.GetCount(); ++i)
            {
                if (self->closing_refs[i] == ref)
                    return true;
            }

            return false;
        }

        /// 尽量在受理边界内取得图关闭票据；失败不撤销受理，由 Pump 重试。
        void TryClaimClosing(Entry &entry) noexcept
        {
            if (entry.closing_claimed)
                return;

            ResourceDependencyGraph *const live_graph = ResolveGraph();

            if (!live_graph)
                return;

            uint64 serial = 0;

            if (live_graph->ClaimClosing(ResourceRef::Of(entry.handle), serial) ==
                ResourceDependencyGraph::ClosingClaim::Accepted)
            {
                entry.closing_claimed = true;
                entry.closing_serial  = serial;
            }
        }

        void DetachProbe() noexcept
        {
            if (lifetime && lifetime->graph)
                lifetime->graph->RemoveExternalClosingProbe(&ProbeClosing, this);
        }

    public:

        BufferLifecycleBook() = default;

        ~BufferLifecycleBook()
        {
            // 图若已先行析构，信标里的指针为空：此时探头随图一起消失，不得回访。
            DetachProbe();
        }

        BufferLifecycleBook(const BufferLifecycleBook &) = delete;
        BufferLifecycleBook &operator=(const BufferLifecycleBook &) = delete;

        /**
         * 绑定依赖图与管理域。绑定必须取得图寿命信标；失败时保持未绑定并
         * fail-closed（未绑定 ⇒ 受理一律拒绝）。
         */
        bool Bind(ResourceDependencyGraph &dependency_graph, const uint64 domain) noexcept
        {
            if (domain == 0)
                return false;

            if (bound_domain != 0 && bound_domain != domain)
                return false;

            if (!entries.IsEmpty())
                return false;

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

        bool IsBound() const noexcept { return bound_domain != 0 && GraphProvenAlive(); }
        uint64 BoundDomain() const noexcept { return bound_domain; }

        /**
         * 发布前预留一条记录的容量。
         *
         * 这是「析构时不再分配」的前提：登记成功后，受理只改状态。预留失败 ⇒
         * 调用方不得发布资源。
         */
        bool Reserve() noexcept
        {
            try
            {
                entries.Reserve(entries.GetCount() + 1);
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        /// 登记刚提交的身份：记录必须在句柄交付给调用方之前建立（Live）。
        /// 失败 ⇒ 调用方必须撤销登记且不得交付句柄。
        BufferLifecycleAccept Register(const Handle handle)
        {
            if (!handle.IsValid() || handle.GetKind() != ResourceKind::Buffer)
                return BufferLifecycleAccept::RejectedInvalid;

            if (bound_domain != 0 && handle.Domain() != bound_domain)
                return BufferLifecycleAccept::RejectedWrongDomain;

            if (Find(handle) >= 0)
                return BufferLifecycleAccept::RejectedDuplicate;

            Entry entry;
            entry.handle = handle;

            try
            {
                if (entries.Add(entry) < 0)
                    return BufferLifecycleAccept::RejectedCapacity;
            }
            catch (...)
            {
                return BufferLifecycleAccept::RejectedCapacity;
            }
            ++stats.registered;
            SyncStats();
            return BufferLifecycleAccept::Accepted;
        }

        /**
         * 撤销一条尚未受理退休的 Live 记录。
         *
         * 只用于「登记后未能完成发布」的创建回滚；已进入 Closing 的记录不得撤销
         * （那会丢责任）。
         */
        bool Forget(const Handle handle) noexcept
        {
            const int index = Find(handle);

            if (index < 0 || entries[index].closing)
                return false;

            RemoveAt(index);
            ++stats.forgotten;
            SyncStats();
            return true;
        }

        /**
         * 受理退休意图（幂等）。
         *
         * 受理后新份额与新依赖都被拒绝；已有消费者的份额仍可完成并归还。
         * 本方法**不失效身份、不摘载荷、不销毁**。
         */
        BufferLifecycleAccept RequestRetirement(const Handle handle, void *user = nullptr)
        {
            if (!handle.IsValid() || handle.GetKind() != ResourceKind::Buffer)
                return BufferLifecycleAccept::RejectedInvalid;

            if (bound_domain != 0 && handle.Domain() != bound_domain)
                return BufferLifecycleAccept::RejectedWrongDomain;

            const int index = Find(handle);

            if (index < 0)
                return BufferLifecycleAccept::RejectedUnregistered;

            Entry &entry = entries[index];

            if (entry.closing)
            {
                ++stats.already_accepted;
                return BufferLifecycleAccept::AlreadyAccepted;
            }

            entry.closing = true;
            entry.user    = user;

            // 闭入快照必须先于票据尝试落地：票据失败时新依赖者仍会被拒绝。
            MarkClosingRef(handle);

            // 受理即闭入：票据能拿就在同一调用里拿；拿不到也已经有闭入探针兜底，
            // 新依赖者不会在这个窗口挂上来。
            TryClaimClosing(entry);

            ++stats.accepted;
            SyncStats();
            return BufferLifecycleAccept::Accepted;
        }

        /// 该身份是否已有受理的退休意图（最后一份归还只推进这种身份）。
        bool IsRetireRequested(const Handle handle) const noexcept
        {
            const int index = Find(handle);
            return index >= 0 && entries[index].closing;
        }

        /// 是否允许为该身份发行新份额：必须有记录且尚未受理退休。
        bool CanAcquireShare(const Handle handle) const noexcept
        {
            const int index = Find(handle);
            return index >= 0 && !entries[index].closing;
        }

        /**
         * 该身份当前是否仍被别的资源依赖（只读普查）。
         *
         * 供未登记/兼容路径在退休前做同一份依赖判定，避免设备静默替代 CPU 闭入。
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

        bool IsRegistered(const Handle handle) const noexcept { return Find(handle) >= 0; }

        uint32 PendingCount() const noexcept
        {
            uint32 count = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                if (entries[i].closing)
                    ++count;
            }

            return count;
        }

        uint32 LiveCount() const noexcept
        {
            return static_cast<uint32>(entries.GetCount()) - PendingCount();
        }

        uint32 RecordCount() const noexcept { return static_cast<uint32>(entries.GetCount()); }

        /**
         * 关闭期：把所有仍为 Live 的记录转为 Closing。
         *
         * 上下文关闭意味着这些缓冲不再有合法的后续消费者；已有份额仍会阻止
         * 物理销毁，直到它们归还。返回本次转换的条数。
         */
        uint32 BeginClose() noexcept
        {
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
            SyncStats();
            return marked;
        }

        /**
         * 推进一轮：关闭票据 → 份额 → 依赖者 → 执行器。
         *
         * 关闭票据必须**先于**份额判定：受理即关闭新依赖，否则「仍有份额」的窗口里
         * 还能挂上新依赖者，退休永远收敛不了。份额、依赖、证据任一未证明都保留记录
         * （fail-closed），只是仍在等份额时不再重复领取票据。
         */
        BufferLifecycleReport Pump(const BufferLifecycleDriver &driver)
        {
            BufferLifecycleReport report;
            report.records_before = static_cast<uint32>(entries.GetCount());

            ++stats.pumps;

            if (!driver.execute)
            {
                report.waiting_unknown = PendingCount();
                report.records_after   = static_cast<uint32>(entries.GetCount());
                return report;
            }

            ResourceDependencyGraph *const live_graph = ResolveGraph();

            // 倒序：删除当前项不影响尚未处理的项。
            for (int i = entries.GetCount() - 1; i >= 0; --i)
            {
                Entry &entry = entries[i];

                if (!entry.closing)
                    continue;

                ++report.closing;

                // 闭入必须与「受理」同一边界：一旦受理就立刻取得图关闭票据，
                // 否则仍有份额期间新依赖者还能挂上来，退休将永远等不到收敛。
                if (!entry.closing_claimed)
                {
                    if (!live_graph)
                    {
                        ++report.waiting_unknown;
                        ++stats.waited_unknown;
                        continue;
                    }

                    uint64 serial = 0;

                    switch (live_graph->ClaimClosing(ResourceRef::Of(entry.handle), serial))
                    {
                        case ResourceDependencyGraph::ClosingClaim::Accepted:
                            entry.closing_claimed = true;
                            entry.closing_serial  = serial;
                            break;

                        case ResourceDependencyGraph::ClosingClaim::Stale:
                            // 身份已被权威证明死亡：没有后续责任可履行。
                            RemoveAt(i);
                            ++report.stale;
                            ++stats.stale_removed;
                            continue;

                        default:
                            ++report.waiting_unknown;
                            ++stats.waited_unknown;
                            continue;
                    }
                }

                const uint32 shares = driver.live_shares
                                        ? driver.live_shares(driver.owner, entry.handle)
                                        : 0;

                if (shares != 0)
                {
                    ++report.waiting_shares;
                    ++stats.waited_shares;
                    continue;
                }

                UnloadAdmission dependent_state = UnloadAdmission::InvalidTarget;
                const ResourceDependencyGraph::DependencySet snapshot =
                    admission.PrepareSet(ResourceRef::Of(entry.handle), dependent_state);

                if (!snapshot.valid)
                {
                    ++report.waiting_unknown;
                    ++stats.waited_unknown;
                    continue;
                }

                if (snapshot.count != 0)
                {
                    ++report.waiting_dependencies;
                    ++stats.waited_dependencies;
                    continue;
                }

                switch (driver.execute(driver.owner, entry.handle, entry.user))
                {
                    case BufferLifecycleExecute::Retired:
                        if (!FinishClosing(live_graph, entry))
                        {
                            // 图关闭票据未撤销 ⇒ 记录不能丢，否则准入永久关闭。
                            ++report.waiting_unknown;
                            ++stats.waited_unknown;
                            continue;
                        }

                        RemoveAt(i);
                        ++report.retired;
                        ++stats.retired;
                        break;

                    case BufferLifecycleExecute::Stale:
                        if (!FinishClosing(live_graph, entry))
                        {
                            ++report.waiting_unknown;
                            ++stats.waited_unknown;
                            continue;
                        }

                        RemoveAt(i);
                        ++report.stale;
                        ++stats.stale_removed;
                        break;

                    case BufferLifecycleExecute::Waiting:
                        ++report.waiting_evidence;
                        ++stats.waited_evidence;
                        break;
                }
            }

            report.records_after = static_cast<uint32>(entries.GetCount());
            SyncStats();
            return report;
        }

        /// 记录是否已全部收敛（关闭对账用）。份额与依赖不在其中，必须另行报告。
        bool IsClean() const noexcept { return entries.IsEmpty(); }

        BufferLifecycleStats GetStats() const noexcept
        {
            SyncStats();
            return stats;
        }

        /// 诊断：只读列举记录（拥有者线程）。
        template<typename Visitor>
        void Visit(Visitor &&fn) const noexcept
        {
            for (int i = 0; i < entries.GetCount(); ++i)
                fn(entries[i].handle, entries[i].closing);
        }
    };//class BufferLifecycleBook
}//namespace hgl::graph
