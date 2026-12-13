#pragma once

/**
 * ResourceRetirementDrain —— 持有份额 → 依赖图准入 → 退休执行 的统一泵动入口
 * （阶段 C02 的管理器侧接线）。
 *
 * 为什么需要它：最后一份份额归还只让注册表留下「待交接身份」，真正把责任交给
 * 退休簿、清理已死身份的记录、再按依赖与完成证据推进退休，这一步此前散落在各
 * 管理器的私有泵里（或干脆没有）。任何一处漏掉都会表现为「份额已归还但资源永远
 * 不回收」或「容量被历史记录耗尽」。
 *
 * 本类只编排顺序，不新增状态：
 *
 *   ① 枚举待交接身份并逐条调用 `HandoffPendingReturn`（失败保留责任，由调用方
 *      按返回的统计决定是否重试）；
 *   ② 调用 `ReapStalePendingReturns` 清掉权威证明已失效的待交接记录；
 *   ③ 泵动退休簿（依赖判定与执行器证据都在簿内完成）。
 *
 * 线程契约：与 `ResourceHolderRegistry` / `ResourceRetireBook` 一致，只在拥有者
 * 线程调用。本类会为待交接列表分配临时容量；分配失败**不改变任何责任**（记录
 * 仍在注册表/簿内），只在报告中置 `copy_failed` 说明本轮收集不完整，下一轮重试。
 *
 * `Clean()` 只有在「本轮完整收集、无拒绝、簿与注册表都无残留、且没有仍在世的
 * 使用份额」时才为真：关闭对账不能用「待交接为空」冒充「没有人在用」。
 *
 * 严禁 STL。
 */

#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    /// 一轮泵动的结果归因。字段都是「本轮实际发生」的计数，不是累计值。
    struct ResourceDrainReport
    {
        uint32 pending_seen        = 0;   ///< 本轮实际复制/交接的身份数
        uint32 pending_available   = 0;   ///< 进入收集时注册表报告的待交接身份数
        uint32 handed_off          = 0;   ///< 本轮成功交给退休簿的条数
        uint32 handoff_idempotent  = 0;   ///< 已由本簿持有同一请求（幂等）
        uint32 handoff_stale       = 0;   ///< 身份已失效：等待下一步按证明回收
        uint32 handoff_rejected    = 0;   ///< 其余拒绝（容量/权威/域/上下文冲突）
        uint32 reaped              = 0;   ///< 因身份已证明失效而被清掉的待交接记录
        uint32 retired             = 0;   ///< 本轮真正执行完成的退休条数
        uint32 book_pending        = 0;   ///< 泵动后退休簿仍持有的记录数
        uint32 pending_after       = 0;   ///< 泵动后注册表仍持有的待交接记录数
        uint32 live_shares         = 0;   ///< 泵动后仍未归还的使用份额（关闭报告须单列）
        uint32 abandoned_orphans   = 0;   ///< 本注册表实例已随析构转交、只剩持久台账记录的责任数
        uint32 abandoned_unknown   = 0;   ///< 台账中无法归因到任何 owner 的溢出残留（全局未知，不得判 clean）
        uint32 copy_failed         = 0;   ///< 1 = 本轮收集不完整（未拿到全部待交接身份）

        /// 本轮是否「可证明已经关干净」：不接受任何未观测或未收集的残留。
        ///
        /// `abandoned_orphans` 属于本注册表实例已经消亡的身份（封口时的残留），
        /// 本轮注册表确实无法替它履行退休 —— 但「无法履行」不是「干净」：
        /// 只要还有一份责任没人履行，关闭结果就必须是非成功。
        bool Clean() const noexcept
        {
            return copy_failed == 0 && pending_seen == pending_available &&
                   handoff_rejected == 0 &&
                   book_pending == 0 && pending_after == 0 && live_shares == 0 &&
                   abandoned_orphans == 0 && abandoned_unknown == 0;
        }
    };

    template<typename Tag>
    class ResourceRetirementDrain
    {
    public:

        using Registry = ResourceHolderRegistry<Tag>;
        using Book     = ResourceRetireBook<Tag>;
        using Handle   = ResourceHandle<Tag>;

        /**
         * 推进一轮：交接待归还身份 → 清理死身份记录 → 泵动退休簿。
         *
         * @param holders          本资源类别的份额注册表（必须比退休簿活得久）
         * @param domain           本类别的管理域；与簿的绑定域不一致时交接会被拒
         * @param book             已绑定依赖图与管理域的退休簿
         * @param owner            `execute` 的上下文
         * @param execute          退休执行器；返回 Waiting 表示证据未到，记录保留
         */
        static ResourceDrainReport Pump(Registry &holders,
                                        const uint64 domain,
                                        Book &book,
                                        void *owner,
                                        typename Book::ExecuteFn execute)
        {
            ResourceDrainReport report;

            // 显式泵动入口：先把跨线程析构留下的责任收进槽表，再统计待交接数。
            // 只读查询不再隐式收割，收敛职责集中在这里（帧边界/关闭泵同口径）。
            holders.DrainOrphans();

            const uint32 expected = holders.PendingReturnCount();

            report.pending_available = expected;

            // ① 先收集：交接会改写注册表槽位，遍历期间不得直接修改。
            //
            // 只有 Reserve 会分配，也只有它会失败。把它单独放在 try 里，随后的
            // 遍历就只需要往已预留的容量里追加，不会抛异常 —— 这样既不用 broad
            // catch 掩盖「遍历/交接逻辑本身出错」，也不会在异常发生时留下半轮
            // 「看起来跑过」的假象。
            ValueArray<Handle> pending;
            bool collected = false;

            try
            {
                pending.Reserve(static_cast<int>(expected));
                collected = true;
            }
            catch (...)
            {
                // 分配失败不是责任丢失：未复制的条目仍留在注册表，下一轮重试。
                report.copy_failed = 1;
            }

            if (collected)
            {
                holders.VisitPendingReturns([&pending](const Handle handle)
                {
                    pending.Add(handle);
                });
            }

            report.pending_seen = static_cast<uint32>(pending.GetCount());

            if (report.pending_seen != report.pending_available)
            {
                // 收集到的条数与进入时的普查不一致：不得把缺的部分当成「没有」。
                report.copy_failed = 1;
            }

            for (int i = 0; i < pending.GetCount(); ++i)
            {
                switch (holders.HandoffPendingReturn(pending[i], domain, book))
                {
                    case HolderHandoffStatus::Accepted:
                        ++report.handed_off;
                        break;

                    case HolderHandoffStatus::AlreadyPending:
                        ++report.handoff_idempotent;
                        break;

                    case HolderHandoffStatus::StaleIdentity:
                        ++report.handoff_stale;
                        break;

                    default:
                        // 失败必须保留责任，下一轮自动重试。
                        ++report.handoff_rejected;
                        break;
                }
            }

            // ② 退休簿按依赖与完成证据推进（完成后身份才失效）。
            if (execute)
                report.retired = book.Pump(owner, execute);

            // ③ 身份已死 = 没有后续责任可履行，清掉以免长期占用容量。
            report.reaped = holders.ReapStalePendingReturns();

            report.book_pending = book.PendingCount();
            report.pending_after = holders.PendingReturnCount();
            report.live_shares   = holders.LiveShareCount();

            // 已随旧注册表析构、只存在于持久台账的责任：不消费（没有注册表可以
            // 履行它），但必须让本轮报告看得见，而不是被「Clean」掩盖。只统计
            // 本注册表实例（owner_id），不把同 Tag 的其它注册表算进来。
            report.abandoned_orphans =
                ResourceHolderOrphanLedger<Tag>::Instance().PendingCountFor(holders.OwnerID());
            report.abandoned_unknown =
                ResourceHolderOrphanLedger<Tag>::Instance().UnattributedCount();

            return report;
        }
    };

    /**
     * 把「最后一份归还」同一步交接给退休簿的钩子上下文。
     *
     * 装上后 `ReleaseShare` 的最后一次归还就会同步调用 `HandoffPendingReturn`：
     * 退休簿受理即关闭依赖图准入，因此「份额已归零」与「不再接受新依赖」之间
     * 不再有窗口。未装钩子或钩子失败时，注册表照旧保留 `pending_return`，
     * `ResourceRetirementDrain::Pump` 仍然会重试 —— 两条路径收敛到同一责任。
     *
     * 寿命：本对象必须比注册表的钩子安装期活得久（管理器的成员），卸载用
     * `Uninstall()`；与注册表一致，只在拥有者线程使用。
     */
    template<typename Tag>
    struct LastReturnHandoff
    {
        using Registry = ResourceHolderRegistry<Tag>;
        using Book     = ResourceRetireBook<Tag>;
        using Handle   = ResourceHandle<Tag>;

        Registry &holders;
        Book     &book;
        uint64    domain = 0;

        /// 已安装外部闭入探针的图（不拥有；`Uninstall` 时撤销）。
        ResourceDependencyGraph *probe_graph = nullptr;

        /// 探针所在图的寿命信标：图先于本对象销毁时，`Uninstall` 不得解引用它。
        SharedPtr<ResourceDependencyGraphCookie> probe_lifetime;

        uint32 accepted = 0;                  ///< 当场受理（含幂等）的次数
        uint32 rejected = 0;                  ///< 当场被拒、留给泵动重试的次数
        HolderHandoffStatus last_rejected_status = HolderHandoffStatus::Accepted;

        LastReturnHandoff(Registry &h, const uint64 d, Book &b)
            : holders(h), book(b), domain(d) {}

        LastReturnHandoff(const LastReturnHandoff &) = delete;
        LastReturnHandoff &operator=(const LastReturnHandoff &) = delete;

        /// 依赖图闭入探针：待交接身份（无论退休簿是否已受理）都不得再被登记依赖。
        static bool ProbeClosing(void *user, const ResourceRef ref) noexcept
        {
            const LastReturnHandoff *const self = static_cast<const LastReturnHandoff *>(user);
            return self && self->holders.HasPendingReturnRef(ref);
        }

        static bool OnLastReturn(void *user, const Handle handle) noexcept
        {
            LastReturnHandoff *const self = static_cast<LastReturnHandoff *>(user);

            if (!self)
                return false;

            const HolderHandoffStatus status =
                self->holders.HandoffPendingReturn(handle, self->domain, self->book);

            if (status == HolderHandoffStatus::Accepted ||
                status == HolderHandoffStatus::AlreadyPending)
            {
                ++self->accepted;
                return true;
            }

            ++self->rejected;
            self->last_rejected_status = status;
            return false;
        }

        /**
         * 安装钩子与依赖图闭入探针。
         *
         * 只装钩子时，被拒的交接不会关闭依赖准入；把图一并传入才能让
         * 「最后一份已归还」立刻拒绝新依赖者，不必等退休簿受理。
         *
         * @return false = 探针无法登记（分配失败）。此时钩子已回滚，调用方不得
         *         把依赖准入当成已受保护。
         */
        /**
         * 撤掉本对象的探针。
         *
         * 图已析构（信标里的指针被置空）⇒ 探针随图消失，不能解引用旧地址。
         */
        void DetachProbe() noexcept
        {
            if (!probe_graph)
                return;

            // 寿命门内撤装：图已析构时 Get() 为空；正在析构时等本次调用退出。
            {
                ResourceDependencyGraphCallScope scope(probe_lifetime);

                if (ResourceDependencyGraph *live_graph = scope.Get();
                    live_graph && live_graph == probe_graph)
                    live_graph->RemoveExternalClosingProbe(&ProbeClosing, this);
            }

            probe_graph    = nullptr;
            probe_lifetime = SharedPtr<ResourceDependencyGraphCookie>();
        }

        /**
         * 安装钩子与依赖图闭入探针。
         *
         * 只装钩子时，被拒的交接不会关闭依赖准入；把图一并传入才能让
         * 「最后一份已归还」立刻拒绝新依赖者，不必等退休簿受理。
         *
         * @return false = 探针无法登记（分配失败）。此时钩子已回滚，调用方不得
         *         把依赖准入当成已受保护。
         */
        bool Install(ResourceDependencyGraph *graph = nullptr) noexcept
        {
            // 换图安装：先撤掉旧探针，避免它永久留在旧图上。
            DetachProbe();

            holders.SetLastReturnHook(&OnLastReturn, this);

            if (!graph)
                return true;

            // 探针撤装必须能证明图仍在世：管理器关闭顺序未必保证本对象先于图。
            SharedPtr<ResourceDependencyGraphCookie> lifetime = graph->ShareLifetime();

            if (!lifetime || !graph->AddExternalClosingProbe(&ProbeClosing, this))
            {
                holders.SetLastReturnHook(nullptr, nullptr);
                return false;
            }

            probe_graph    = graph;
            probe_lifetime = lifetime;
            return true;
        }

        void Uninstall() noexcept
        {
            holders.SetLastReturnHook(nullptr, nullptr);
            DetachProbe();
        }
    };
}//namespace hgl
