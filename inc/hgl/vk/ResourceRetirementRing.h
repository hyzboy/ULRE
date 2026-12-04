#pragma once

/**
 * ResourceRetirementRing —— 把「句柄失效」与「物理销毁」严格解耦的运行时卸载环。
 *
 * 两次动作，两个时刻，互不等待：
 *
 *   1. `Retire(handle, token)`
 *        · 先向队列预留记录容量（失败 ⇒ 什么都变）；
 *        · 再 `ReleaseSlot`：句柄当场失效，载荷要么直接入队，要么因 CPU 借用
 *          推迟到借用归还；
 *        · 提交时不分配、不失败。
 *   2. `Pump(oracle)`
 *        · 借用归还后出现的载荷先与它预留的 GPU 凭据重新关联；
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
#include <hgl/vk/DeferredRetirementQueue.h>

namespace hgl::graph
{
    template<typename Tag, typename Payload>
    class ResourceRetirementRing
    {
    public:

        using Handle = ResourceHandle<Tag>;
        using Map    = GenerationalSlotMap<Tag, Payload>;
        using PendingRelease = typename Map::PendingRelease;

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
            uint64 orphan_kept = 0;       ///< 找不到预留凭据的载荷（fail-closed 保留）
        };

    private:

        struct Waiting
        {
            uint32             index      = 0;
            uint32             generation = 0;
            GpuSubmissionToken token;
            const char *       reason     = nullptr;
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

        static void DestroyPayload(void * /*owner*/, void *payload)
        {
            delete static_cast<Payload *>(payload);
        }

    public:

        ResourceRetirementRing(GenerationalSlotMap<Tag, Payload> &slot_map,
                               DeferredRetirementQueue &deferred,
                               const bool cpu_only_ring = false)
            : slots(&slot_map), retirement(&deferred), cpu_only(cpu_only_ring),
              source_identity(reinterpret_cast<void *>(static_cast<uintptr_t>(NextSourceId()))) {}

        ~ResourceRetirementRing() = default;

        ResourceRetirementRing(const ResourceRetirementRing &) = delete;
        ResourceRetirementRing &operator=(const ResourceRetirementRing &) = delete;

        /// 登记一个载荷并取得句柄（载荷所有权自此归本环：退役后由 Pump 销毁）。
        Handle Acquire(Payload *payload)
        {
            if (!payload)
            {
                ++stats.retire_rejected;
                return Handle();
            }

            const Handle handle = slots->Acquire(payload);
            if (handle.IsValid())
                ++stats.live;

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
         * `RetiredPendingUses` 表示：句柄已当场失效，但仍有 CPU 借用，载荷要等
         * 借用归还后才交给队列 —— 这不是失败，不能与「什么都没发生」混为一谈。
         */
        enum class RetireResult : uint8
        {
            Retired = 0,          ///< 已受理，载荷已入队（或已销毁 —— CPU-only）
            RetiredPendingUses,   ///< 已受理，仍等待 CPU 借用归还
            RejectedStale,        ///< 句柄无效/已失效：未做任何事
            RejectedNoToken,      ///< 没有可判定的完成凭据：未做任何事
            RejectedQueue,        ///< 队列预留/提交失败：资源仍 Alive
            RejectedDependents,   ///< 仍有依赖者（由上层准入保证，本环不自行放行）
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

            // ① 预留：失败 ⇒ 资源仍 Alive，所有权不变。
            if (!retirement->Reserve())
            {
                ++stats.retire_rejected;
                ++stats.rejected_queue;
                return RetireResult::RejectedQueue;
            }

            // ② 失效身份并交出/推迟载荷。
            Payload *handed = nullptr;
            const SlotReleaseResult result = slots->ReleaseSlot(handle, handed);

            if (result == SlotReleaseResult::Failed)
            {
                retirement->CancelReservation();
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return RetireResult::RejectedStale;
            }

            if (result == SlotReleaseResult::Released)
            {
                // ③ 提交：不分配、不失败（容量已预留）。
                if (!retirement->CommitReservation(handed, source_identity, DestroyPayload,
                                                   token, reason))
                {
                    // 预留已消费但提交失败属内部违约：载荷所有权不能丢，按泄漏计数。
                    ++stats.retire_rejected;
                    ++stats.rejected_queue;
                    return RetireResult::RejectedQueue;
                }

                ++stats.retired;
                return RetireResult::Retired;
            }

            // DeferredUses：句柄已失效，载荷在最后一次借用归还时出现。
            // 预留保留，凭据记在这里，等待 Pump 关联。
            waiting.Add(Waiting{handle.Index(), handle.Generation(), token, reason});

            ++stats.retired;
            ++stats.retired_deferred;
            return RetireResult::RetiredPendingUses;
        }

        /**
         * CPU-only 环的无票据退役（rh2-retire-transaction）。
         *
         * 「NoUses 无需 token」必须由环的构造方式**证明**：只有显式声明为
         * CPU-only 的环才允许免票据；含 GPU 载荷的环调用本接口一律拒绝，
         * 绝不用 CPU 结论冒充 GPU 完成证明。
         */
        RetireResult RetireCpuOnly(const Handle handle, const char *reason = nullptr)
        {
            if (!cpu_only)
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
                // 没有 GPU 使用 ⇒ 无需等待完成证明，当场销毁且只销毁一次。
                DestroyPayload(nullptr, handed);

                ++stats.retired;
                ++stats.destroyed;
                return RetireResult::Retired;
            }

            // 仍有 CPU 借用：等归还后再销毁（同样无需 GPU 凭据）。
            waiting.Add(Waiting{handle.Index(), handle.Generation(), GpuSubmissionToken(), reason});

            ++stats.retired;
            ++stats.retired_deferred;
            return RetireResult::RetiredPendingUses;
        }

        /// 泵一次：先关联借用归还的载荷，再销毁**本环**已证明完成的载荷。
        int Pump(const SubmissionCompletionOracle *oracle)
        {
            AssociateDeferredReleases();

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

        /// 本环的稳定来源身份（诊断/测试：同址重建必须得到不同值）。
        uint64 SourceIdentityForTesting() const noexcept
        {
            return static_cast<uint64>(reinterpret_cast<uintptr_t>(source_identity));
        }

    private:

        void AssociateDeferredReleases()
        {
            ValueArray<PendingRelease> arrived;
            slots->TakePendingReleaseRecords(arrived);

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

                if (found < 0)
                {
                    // 没有预留凭据：绝不能凭空销毁（可能是流送取消等其它路径）。
                    ++stats.orphan_kept;
                    continue;
                }

                const Waiting entry = waiting[found];
                waiting.DeleteSwap(found);

                // CPU-only 环没有 GPU 完成证明可等：借用归还即销毁。
                if (cpu_only)
                {
                    DestroyPayload(nullptr, release.payload);
                    ++stats.committed_deferred;
                    ++stats.destroyed;
                    continue;
                }

                if (!retirement->CommitReservation(release.payload, source_identity, DestroyPayload,
                                                   entry.token, entry.reason))
                {
                    ++stats.rejected_queue;
                    continue;
                }

                ++stats.committed_deferred;
            }
        }
    };
}//namespace hgl::graph

