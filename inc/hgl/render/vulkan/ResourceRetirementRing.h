#pragma once

/**
 * ResourceRetirementRing —— 把「句柄失效」与「物理销毁」严格解耦的运行时卸载环。
 *
 * 两次动作，两个时刻，互不等待：
 *
 *   1. `Retire(handle, token)`
 *        · **先准备**：取销毁票据、向队列预留（绑定 index/generation）、备好
 *          等待表容量 —— 任一失败 ⇒ 什么都不变（句柄仍 Alive、所有权不变）；
 *        · 再 `ReleaseSlot`：句柄当场失效，载荷要么直接入队，要么因 CPU 借用
 *          推迟到借用归还；
 *        · 提交时不分配、不失败；推迟路径归还队列容量，补交时重新预留。
 *   2. `Pump(oracle)`
 *        · 借用归还后出现的载荷先挂到它的等待项上，再凭预留重新交给队列；
 *        · 交付失败**保留载荷与等待项**，下次 Pump 重试（绝不丢载荷）；
 *        · 只有同一凭据被证明完成，才调用销毁回调 `delete`。
 *
 * 旧实现（先 Enqueue 再 Release）的问题是：Release 因借用返回空，于是
 * 「已入队、已失效、却报告失败」。本实现改为**预留 → 提交**：失败路径不产生
 * 任何副作用，成功路径的结论可区分「已入队」与「等待借用」。
 *
 * 没有 token 就 `Retire` 不了东西 —— 调用方得先有一次真实提交。
 * 没有会释放它的证明，它就一直留在队列里（fail-closed，宁可泄漏也不 UAF）。
 */

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ManagedResource.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    template<typename Tag, typename Payload>
    class ResourceRetirementRing
    {
    public:

        using Handle = ResourceHandle<Tag>;
        using Map    = GenerationalSlotMap<Tag, Payload>;
        using PendingRelease = typename Map::PendingRelease;

        /// 唯一销毁授权表（按载荷类型全局唯一，比本环活得久）。
        using Ledger = PayloadLedger<Payload>;
        using Ticket = typename Ledger::Ticket;

        struct Stats
        {
            uint32 live       = 0;   ///< 当前仍在表内（可解析）的槽位
            uint64 retired    = 0;   ///< 历史退役次数（句柄已失效）
            uint64 destroyed  = 0;   ///< 历史物理销毁次数
            uint64 retire_rejected = 0;

            uint64 rejected_stale  = 0;   ///< 句柄已失效（含重复退役）
            uint64 rejected_token  = 0;   ///< 没有可判定的提交凭据
            uint64 rejected_queue  = 0;   ///< 退役队列拒收（容量/回调缺失）

            uint64 retired_deferred = 0;  ///< 因 CPU 借用推迟入队的退役
            uint64 committed_deferred = 0;///< 借用归还后成功补交的载荷
            uint64 commit_deferred = 0;   ///< 提交违约后转为等待重试的载荷（rh2-retire-transaction）
            uint64 orphan_kept = 0;       ///< 找不到预留凭据的载荷（fail-closed 保留）

            // ── rh2-single-owner：所有权与销毁授权可判定 ────────────────
            uint64 adopted = 0;              ///< 登记进授权表的成功次数
            uint64 rejected_duplicate_owner = 0; ///< 同一载荷已有所有者 ⇒ 拒绝
            uint64 rollback_destroyed = 0;   ///< 登记后未能交付 ⇒ 当场恰好销毁一次
            uint64 owner_adopted_late = 0;   ///< 补交时查无登记 ⇒ 先补登记再交给队列
            uint64 owner_abandoned = 0;      ///< 本环析构时摘除的登记（未销毁）
            uint64 discarded = 0;            ///< DiscardAll 销毁的载荷数
        };

    private:

        struct Waiting
        {
            uint32             index      = 0;
            uint32             generation = 0;
            GpuSubmissionToken token;
            const char *       reason     = nullptr;

            /// 挂上的载荷（借用归还，或提交违约转重试）；交付失败时**留在这里**。
            Payload *          payload    = nullptr;

            /// 本条的免票据依据是「设备级静默已证明」而不是「域内无 GPU 使用」。
            /// 由 `RetireQuiesced` 置位；`DeliverWaiting` 据此走静默销毁分支。
            bool               quiesced   = false;
        };

        Map *                    slots      = nullptr;
        DeferredRetirementQueue *retirement = nullptr;

        /// 只含 CPU 载荷的环：没有 GPU 使用，退免票据；含 GPU 载荷的环必须带凭据。
        bool                     cpu_only   = false;

        ValueArray<Waiting> waiting;

        /// 稳定来源身份：用递增序号而不是 `this` 地址。同址重建的两个环因此
        /// 不会互相认领对方的退役记录（地址相同 ≠ 同一个来源）。
        void *source_identity = nullptr;

        static uint64 NextSourceId() noexcept
        {
            static atom_uint64 counter {1};
            return counter.fetch_add(1);
        }

        Stats stats;

        /**
         * 队列回调：参数是**票据**，不是裸指针（rh2-single-owner）。
         *
         * CN: 本环不再自己 `delete`：只有授权表认得这张票据，才允许释放一次。
         *     票据无效/陌生/已消费 ⇒ 什么都不做，绝不误伤同址的新载荷。
         * EN: The ring never calls `delete`; only the ledger may, and only for a
         *     ticket it still recognizes.
         */
        static void DestroyPayload(void * /*owner*/, void *ticket)
        {
            Ledger::Instance().Destroy(Ledger::DecodeFromPointer(ticket));
        }

        /**
         * 真实使用闭包是否证明「无 GPU 使用」（rh2-retire-transaction）。
         *
         * CN: 只认槽表绑定域在域目录里的 policy。调用方声明的 `cpu_only` 只是
         *     上限，不是证据 —— 把 DeviceBound/WorldBound 域的槽表交给声明为
         *     CPU-only 的环，绝不能因此免掉 GPU 完成证明。查不到域、域已回收、
         *     policy 非 CpuOnly 一律返回 false（fail-closed）。
         * EN: Only the bound domain's recorded policy proves NoUses; a caller
         *     boolean never does. Unknown domains fail closed.
         */
        bool DomainProvesNoGpuUses() const noexcept
        {
            const uint64 domain = slots->GetDomain();
            const ResourceDomainRegistry *authority = slots->GetDomainAuthority();

            if (domain == 0 || !authority)
                return false;

            ResourceDomainInfo info;

            if (!authority->Query(domain, info))
                return false;

            return info.policy == ResourceDomainPolicy::CpuOnly;
        }

        /// 载荷 → 交给队列的票据；查无登记时补登记（保证「仍能释放」）并计数。
        void *TicketForQueue(Payload *payload)
        {
            if (!payload)
                return nullptr;

            Ticket ticket = Ledger::Instance().Find(payload);

            if (!ticket.IsValid())
            {
                ticket = Ledger::Instance().Adopt(payload, source_identity);
                ++stats.owner_adopted_late;
            }

            if (!ticket.IsValid())
                return nullptr;

            Ledger::Instance().MarkInFlight(ticket);

            return Ledger::EncodeToPointer(ticket);
        }

    public:

        ResourceRetirementRing(GenerationalSlotMap<Tag, Payload> &slot_map,
                               DeferredRetirementQueue &deferred,
                               const bool cpu_only_ring = false)
            : slots(&slot_map), retirement(&deferred), cpu_only(cpu_only_ring),
              source_identity(reinterpret_cast<void *>(static_cast<uintptr_t>(NextSourceId()))) {}

        ~ResourceRetirementRing()
        {
            // 环没了，本环名下的登记就再也没人能兑现：摘除登记（不销毁），
            // 把地址还给分配器，避免同址重建被旧记录永久占用。
            stats.owner_abandoned +=
                static_cast<uint64>(Ledger::Instance().AbandonByOwner(source_identity, true));
        }

        ResourceRetirementRing(const ResourceRetirementRing &) = delete;
        ResourceRetirementRing &operator=(const ResourceRetirementRing &) = delete;

        /**
         * 登记一个载荷并取得句柄。
         *
         * CN: 载荷所有权自此归本环（退役后由 Pump 经授权表销毁）。登记即取用
         *     唯一销毁授权：同一载荷再次登记会被拒（一个载荷只能有一个所有者）；
         *     槽表分配失败 ⇒ 当场销毁刚登记的载荷并返回无效句柄，调用方无需
         *     也无法再自行 `delete`（真实创建失败回滚，恰好一次）。
         * EN: Acquire takes ownership. Duplicate adoption is rejected; a slot-map
         *     failure rolls back by destroying the payload exactly once.
         */
        Handle Acquire(Payload *payload)
        {
            if (!payload)
            {
                ++stats.retire_rejected;
                return Handle();
            }

            const Ticket ticket = Ledger::Instance().Adopt(payload, source_identity);

            if (!ticket.IsValid())
            {
                // 已有所有者：绝不覆盖既有拥有关系。
                ++stats.retire_rejected;
                ++stats.rejected_duplicate_owner;
                return Handle();
            }

            const Handle handle = slots->Acquire(payload);

            if (!handle.IsValid())
            {
                // 登记已成功但槽表拒收：由授权表当场销毁，恰好一次；槽位随即可复用。
                Ledger::Instance().Destroy(ticket);

                ++stats.rollback_destroyed;

                return handle;
            }

            ++stats.live;
            ++stats.adopted;

            return handle;
        }

        /// 句柄 → 载荷（失效返回 nullptr）
        Payload *Resolve(const Handle handle) const
        {
            return slots->PeekForDiagnostics(handle);
        }

        /**
         * 运行期退役的详细结论（rh2-retire-transaction）。
         *
         * `RetiredPendingUses` 表示：句柄已当场失效，但载荷还没交给队列 ——
         * 要么仍有 CPU 借用要等归还，要么提交违约转为等待重试。这不是失败，
         * 不能与「什么都没发生」混为一谈。
         */
        enum class RetireResult : uint8
        {
            Retired = 0,          ///< 已受理，载荷已入队（或已销毁 —— CPU-only）
            RetiredPendingUses,   ///< 已受理，仍等待 CPU 借用归还
            RetirementAccepted,   ///< 退休意图已被管理侧可靠受理，但证据/份额未收敛：身份仍有效
            RejectedStale,        ///< 句柄无效/已失效：未做任何事
            RejectedNoToken,      ///< 没有可判定的完成凭据：未做任何事
            RejectedQueue,        ///< 队列预留失败：资源仍 Alive
            RejectedDependents,   ///< 仍有依赖者（由上层准入保证，本环不自行放行）
            RejectedEvidence,     ///< 用途/覆盖证据不足或不可判定：未做任何事
        };

        /**
         * 运行期退役。
         *
         * @return false = 没有发生任何状态变化（句柄仍有效、载荷所有权不变）。
         *         true  = 句柄已失效；载荷已入队，或等待 CPU 借用归还后入队。
         */
        bool Retire(const Handle handle, const GpuSubmissionToken &token,
                    const char *reason = nullptr)
        {
            const RetireResult result = RetireDetailed(handle, token, reason);

            return result == RetireResult::Retired
                || result == RetireResult::RetiredPendingUses;
        }

        /// 带原因的退役结论；拒绝时不得改变任何状态。
        RetireResult RetireDetailed(const Handle handle, const GpuSubmissionToken &token,
                                    const char *reason = nullptr)
        {
            if (!slots->IsAlive(handle))
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            if (!token.IsValid())
            {
                ++stats.retire_rejected;
                ++stats.rejected_token;
                return RetireResult::RejectedNoToken;
            }

            // ① 准备阶段：**一切可能失败的分配都发生在身份失效之前**。
            //    登记/票据、队列预留、等待表容量三者任一失败 ⇒ 资源仍 Alive、
            //    所有权与索引不变，调用方无需回滚任何东西。
            Payload *const payload = slots->PeekForDiagnostics(handle);

            if (!payload)
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            void *ticket = nullptr;

            try
            {
                ticket = TicketForQueue(payload);
            }
            catch (...)
            {
                ticket = nullptr;   // 授权表分配失败：当作准备失败处理
            }

            if (!ticket)
            {
                ++stats.retire_rejected;
                ++stats.rejected_queue;
                return RetireResult::RejectedQueue;
            }

            DeferredRetirementQueue::RetirementReservation reservation;

            if (!retirement->Reserve(reservation, handle.Index(), handle.Generation()))
            {
                Ledger::Instance().UnmarkInFlight(Ledger::DecodeFromPointer(ticket));
                ++stats.retire_rejected;
                ++stats.rejected_queue;
                return RetireResult::RejectedQueue;
            }

            try
            {
                waiting.Reserve(waiting.GetCount() + 1);
            }
            catch (...)
            {
                retirement->CancelReservation(reservation);
                Ledger::Instance().UnmarkInFlight(Ledger::DecodeFromPointer(ticket));
                ++stats.retire_rejected;
                ++stats.rejected_queue;
                return RetireResult::RejectedQueue;
            }

            // ② 失效身份并交出/推迟载荷。
            Payload *handed = nullptr;
            const SlotReleaseResult result = slots->ReleaseSlot(handle, handed);

            if (result == SlotReleaseResult::Failed)
            {
                retirement->CancelReservation(reservation);
                Ledger::Instance().UnmarkInFlight(Ledger::DecodeFromPointer(ticket));
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            if (result == SlotReleaseResult::Released)
            {
                // ③ 提交：不分配、不失败（容量已预留）。交给队列的是**票据**。
                if (!retirement->CommitReservation(reservation, handle.Index(), handle.Generation(),
                                                   ticket, source_identity, DestroyPayload,
                                                   token, reason))
                {
                    // 内部违约兜底：身份**已经失效**，不能谎报「什么都没发生」。
                    // 归还容量、退回 Owned，把载荷挂进已预留容量的等待项，
                    // 下次 Pump 重试补交 —— 既不丢载荷，也不提前销毁。
                    retirement->CancelReservation(reservation);
                    Ledger::Instance().UnmarkInFlight(Ledger::DecodeFromPointer(ticket));

                    waiting.Add(Waiting{handle.Index(), handle.Generation(), token, reason, handed});

                    ++stats.retired;
                    ++stats.retired_deferred;
                    ++stats.commit_deferred;
                    return RetireResult::RetiredPendingUses;
                }

                ++stats.retired;
                return RetireResult::Retired;
            }

            // DeferredUses：句柄已失效，载荷在最后一次借用归还时出现。
            // 队列容量此刻用不上 ⇒ 归还；登记退回 Owned，关闭路径仍能收回载荷。
            retirement->CancelReservation(reservation);
            Ledger::Instance().UnmarkInFlight(Ledger::DecodeFromPointer(ticket));

            waiting.Add(Waiting{handle.Index(), handle.Generation(), token, reason, nullptr});

            ++stats.retired;
            ++stats.retired_deferred;
            return RetireResult::RetiredPendingUses;
        }

        /**
         * CPU-only 环的无票据退役（rh2-retire-transaction）。
         *
         * 「NoUses 无需 token」必须由**真实使用闭包**证明：调用方声明为 CPU-only
         * 只是上限，槽表绑定域的 policy 必须确实是 CpuOnly（见
         * `DomainProvesNoGpuUses`）。含 GPU 载荷的环调用本接口一律拒绝，
         * 绝不用 CPU 结论冒充 GPU 完成证明。
         */
        RetireResult RetireCpuOnly(const Handle handle, const char *reason = nullptr)
        {
            if (!cpu_only || !DomainProvesNoGpuUses())
            {
                ++stats.retire_rejected;
                ++stats.rejected_token;
                return RetireResult::RejectedNoToken;
            }

            if (!slots->IsAlive(handle))
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            // 等待表容量先备好：失效之后不得再有可能失败的分配。
            try
            {
                waiting.Reserve(waiting.GetCount() + 1);
            }
            catch (...)
            {
                ++stats.retire_rejected;
                ++stats.rejected_queue;
                return RetireResult::RejectedQueue;
            }

            Payload *handed = nullptr;
            const SlotReleaseResult result = slots->ReleaseSlot(handle, handed);

            if (result == SlotReleaseResult::Failed)
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            if (result == SlotReleaseResult::Released)
            {
                // 没有 GPU 使用 ⇒ 无需等待完成证明，由授权表当场销毁且只销毁一次。
                Ledger::Instance().Destroy(handed);

                ++stats.retired;
                ++stats.destroyed;
                return RetireResult::Retired;
            }

            // 仍有 CPU 借用：等归还后再销毁（同样无需 GPU 凭据）。
            waiting.Add(Waiting{handle.Index(), handle.Generation(), GpuSubmissionToken(), reason, nullptr});

            ++stats.retired;
            ++stats.retired_deferred;
            return RetireResult::RetiredPendingUses;
        }

        /**
         * 设备级静默已证明时的无票据退役（rhp-buffer-retire）。
         *
         * CN: 与 `RetireCpuOnly` 的区别在于免票据的**依据**：那条靠「域内确实
         *     没有 GPU 使用」，本条靠「整台设备已经静默」——后者只能由设备自己
         *     证明（`Device::IsQuiesceProven()`，`vkDeviceWaitIdle` 成功后
         *     置位的单调事实位）。本环与设备无关，无法自行取证，因此调用方必须
         *     把读到的事实传进来；传 false 一律拒绝，绝不凭空调用方一句声明就
         *     免掉 GPU 完成证明。销毁仍然只经授权表，恰好一次。
         * EN: Quiesce-gated retirement. The proof is a device-level monotonic
         *     fact supplied by the caller; a false claim is rejected outright.
         *     Destruction still goes through the ledger, exactly once.
         */
        RetireResult RetireQuiesced(const Handle handle, const bool quiesce_proven,
                                    const char *reason = nullptr)
        {
            if (!quiesce_proven)
            {
                ++stats.retire_rejected;
                ++stats.rejected_token;
                return RetireResult::RejectedNoToken;
            }

            if (!slots->IsAlive(handle))
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            // 等待表容量先备好：失效之后不得再有可能失败的分配。
            try
            {
                waiting.Reserve(waiting.GetCount() + 1);
            }
            catch (...)
            {
                ++stats.retire_rejected;
                ++stats.rejected_queue;
                return RetireResult::RejectedQueue;
            }

            Payload *handed = nullptr;
            const SlotReleaseResult result = slots->ReleaseSlot(handle, handed);

            if (result == SlotReleaseResult::Failed)
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            Waiting entry;
            entry.index      = handle.Index();
            entry.generation = handle.Generation();
            entry.reason     = reason;
            entry.quiesced   = true;
            entry.payload    = (result == SlotReleaseResult::Released) ? handed : nullptr;

            waiting.Add(entry);

            ++stats.retired;

            if (!entry.payload)
            {
                // 仍有 CPU 借用：归还后由 Pump 走同一条静默销毁分支。
                ++stats.retired_deferred;
                return RetireResult::RetiredPendingUses;
            }

            const int last = waiting.GetCount() - 1;

            if (!DeliverWaiting(waiting[last]))
            {
                // 授权表此刻不可用（进程收尾）：载荷原样留下，绝不裸 delete。
                ++stats.retired_deferred;
                return RetireResult::RetiredPendingUses;
            }

            waiting.DeleteSwap(last);
            return RetireResult::Retired;
        }

        /// 泵一次：先关联借用归还的载荷，再销毁**本环**已证明完成的载荷。
        int Pump(const SubmissionCompletionOracle *oracle)
        {
            AssociateDeferredReleases();

            const int released = retirement->Pump(oracle, source_identity);

            stats.destroyed += static_cast<uint64>(released);

            return released;
        }

        /// 只泵**已入队**的退役记录，绝不收割槽表的 `pending_released`。
        ///
        /// 供「借用归还的延迟收割另有归属」的容器使用：`RenderPass` 由
        /// `DrainDeferredPipelines()` 独占 `TakePendingReleased`。此类容器若改用
        /// `Pump()`，`AssociateDeferredReleases()` 会把那份 CPU 推迟载荷一并取走，
        /// 却因环等待表无匹配项而当孤儿永久泄漏。故这里只销毁本环已证明完成的
        /// 记录。使用此入口的容器须在退役前置拒绝 CPU 借用（`BorrowCountOf`），
        /// 使环等待表恒空，从而无需关联借用归还。
        int PumpEnqueued(const SubmissionCompletionOracle *oracle)
        {
            const int released = retirement->Pump(oracle, source_identity);

            stats.destroyed += static_cast<uint64>(released);

            return released;
        }

        Stats GetStats() const
        {
            Stats snapshot = stats;
            snapshot.live = slots->GetStats().live_count;
            return snapshot;
        }

        /// 仍在等待完成证明的载荷数（**只算本环**）。
        uint32 PendingRetirementCount() const { return retirement->PendingCount(source_identity); }

        /// 仍在等待 CPU 借用归还的退役数。
        uint32 WaitingBorrowCount() const { return static_cast<uint32>(waiting.GetCount()); }

        /**
         * 关闭路径：销毁本环名下**已登记但尚未交给队列**的载荷，返回销毁个数。
         *
         * CN: 测试与容器用它代替裸 `delete` —— 环的登记簿里还留着这个地址，
         *     调用方自行 `delete` 会让同址重建被旧记录永久占用（地址中毒）。
         *     已交给队列的载荷不在这里处理（那是队列的责任，别双释放）。
         * EN: Replaces raw `delete` for payloads the ring still owns.
         */
        int DiscardAll()
        {
            const int destroyed = Ledger::Instance().DiscardByOwner(source_identity);

            // 等待表里的载荷已由授权表销毁（或仍借出）：留着凭据只会在下次
            // Pump 时把已销毁的地址再交一次。
            waiting.Clear();

            stats.destroyed += static_cast<uint64>(destroyed);
            stats.discarded += static_cast<uint64>(destroyed);

            return destroyed;
        }

        /// 授权表统计（诊断：唯一销毁授权的可判定性）。
        typename Ledger::Stats LedgerStats() const { return Ledger::Instance().GetStats(); }

        /// 仍在授权表里存活的载荷数。
        int LedgerLiveCount() const { return Ledger::Instance().LiveCount(); }

        /// 本环的稳定来源身份（诊断/测试：同址重建必须得到不同值）。
        uint64 SourceIdentityForTesting() const noexcept
        {
            return static_cast<uint64>(reinterpret_cast<uintptr_t>(source_identity));
        }

    private:

        /**
         * 尝试把一个已挂上载荷的等待项交给队列。
         *
         * 失败时**不消费票据、不丢载荷**：容量归还、登记退回 Owned，
         * 等待项原样留下，下次 Pump 再试。
         */
        bool DeliverWaiting(Waiting &entry)
        {
            if (entry.quiesced)
            {
                // 设备级静默已证明 ⇒ 不必等 GPU 完成凭据；但销毁授权仍然唯一：
                // 创建端没走 Acquire 的载荷在这里补登记，再经授权表恰好销毁一次。
                auto ticket = Ledger::Instance().Find(entry.payload);

                if (!ticket.IsValid())
                {
                    ticket = Ledger::Instance().Adopt(entry.payload, source_identity);

                    if (ticket.IsValid())
                        ++stats.owner_adopted_late;
                }

                if (!ticket.IsValid())
                    return false;

                if (Ledger::Instance().Destroy(ticket) != ManagedDestroyResult::Destroyed)
                    return false;

                ++stats.destroyed;
                return true;
            }

            if (cpu_only && DomainProvesNoGpuUses())
            {
                // CPU-only 环没有 GPU 完成证明可等：借用归还即由授权表销毁。
                Ledger::Instance().Destroy(entry.payload);
                ++stats.destroyed;
                return true;
            }

            DeferredRetirementQueue::RetirementReservation reservation;

            if (!retirement->Reserve(reservation, entry.index, entry.generation))
                return false;

            void *ticket = nullptr;

            try
            {
                ticket = TicketForQueue(entry.payload);
            }
            catch (...)
            {
                ticket = nullptr;
            }

            if (!ticket)
            {
                retirement->CancelReservation(reservation);
                return false;
            }

            if (!retirement->CommitReservation(reservation, entry.index, entry.generation,
                                               ticket, source_identity, DestroyPayload,
                                               entry.token, entry.reason))
            {
                retirement->CancelReservation(reservation);
                Ledger::Instance().UnmarkInFlight(Ledger::DecodeFromPointer(ticket));
                return false;
            }

            return true;
        }

        void AssociateDeferredReleases()
        {
            ValueArray<PendingRelease> arrived;
            slots->TakePendingReleaseRecords(arrived);

            // ① 先挂载荷：不删除等待项、不消费任何预留。
            for (int a = 0; a < arrived.GetCount(); ++a)
            {
                const PendingRelease &release = arrived[a];

                int found = -1;

                for (int i = 0; i < waiting.GetCount(); ++i)
                {
                    if (waiting[i].index == release.index &&
                        waiting[i].generation == release.generation)
                    {
                        found = i;
                        break;
                    }
                }

                if (found < 0 || waiting[found].payload)
                {
                    // 没有预留凭据（或已挂过载荷）：绝不凭空销毁。
                    ++stats.orphan_kept;
                    continue;
                }

                waiting[found].payload = static_cast<Payload *>(release.payload);
            }

            // ② 再逐项交付：失败保留载荷与等待项，下次 Pump 重试。
            for (int i = 0; i < waiting.GetCount(); )
            {
                if (!waiting[i].payload)
                {
                    ++i;
                    continue;
                }

                if (!DeliverWaiting(waiting[i]))
                {
                    ++stats.rejected_queue;
                    ++i;
                    continue;
                }

                ++stats.committed_deferred;
                waiting.DeleteSwap(i);
            }
        }
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
