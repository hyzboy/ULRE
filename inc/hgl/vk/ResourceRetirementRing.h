#pragma once

/**
 * ResourceRetirementRing —— 把「句柄失效」与「物理销毁」严格解耦的运行时卸载环。
 *
 * 两次动作，两个时刻，互不等待：
 *
 *   1. `Retire(handle, token)`
 *        · 立即 `slots.Release(handle)` ⇒ **句柄当场失效**，此后任何 Resolve 都失败；
 *        · 载荷交给 `DeferredRetirementQueue`，绑上**真实提交凭据**。
 *   2. `Pump(oracle)`
 *        · 只有该凭据被证明完成时，才调用销毁回调 `delete`。
 *
 * 这就是「运行期单资产热卸载」的完整闭环：CPU 侧立刻安全（不会再有消费者拿到它），
 * GPU 侧安全（在飞命令引用它时不会析构）。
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

        struct Stats
        {
            uint32 live       = 0;   ///< 当前仍在表内（可解析）的槽位
            uint64 retired    = 0;   ///< 历史退役次数（句柄已失效）
            uint64 destroyed  = 0;   ///< 历史物理销毁次数
            uint64 retire_rejected = 0; ///< 退役被拒（句柄已失效 / 无 token）

            // ── 拒绝原因细分（R2-4：拒绝必须可归因）──
            uint64 rejected_stale  = 0;   ///< 句柄已失效（含重复退役）
            uint64 rejected_token  = 0;   ///< 没有可判定的提交凭据
            uint64 rejected_queue  = 0;   ///< 退役队列拒收（容量/回调缺失）
        };

    private:

        GenerationalSlotMap<Tag, Payload> *slots        = nullptr;
        DeferredRetirementQueue *          retirement   = nullptr;

        Stats stats;

        static void DestroyPayload(void * /*owner*/, void *payload)
        {
            delete static_cast<Payload *>(payload);
        }

    public:

        ResourceRetirementRing(GenerationalSlotMap<Tag, Payload> &slot_map,
                              DeferredRetirementQueue &deferred)
            : slots(&slot_map), retirement(&deferred) {}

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
            return slots->Resolve(handle);
        }

        /**
         * 运行期退役：句柄**立即**失效，载荷在凭据被证明完成后销毁。
         *
         * 事务顺序（R2-4）：**先准备、后变更**。
         *   1. 探测句柄可解析（`Peek`，不改状态、不计数）；
         *   2. 校验 token 可判定；
         *   3. 先入队；队列拒收 ⇒ 直接返回 false，**句柄仍然有效**、载荷仍归调用方；
         *   4. 入队成功后才让句柄失效。
         *
         * 这样「退役失败」绝不产生半截状态：调用方拿到 false 时可以原样重试或
         * 走关闭路径，不需要另行保留裸指针来"找回"资源。
         *
         * @return false = 没有退役；`GetStats()` 的 `rejected_*` 给出原因。
         */
        bool Retire(const Handle handle, const GpuSubmissionToken &token,
                    const char *reason = nullptr)
        {
            // ① 探测：不改状态、不污染失配计数。
            Payload *payload = slots->Peek(handle);
            if (!payload)
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return false;
            }

            // ② 凭据：没有可判定的完成证据就永远无法证明可回收。
            if (!token.IsValid())
            {
                ++stats.retire_rejected;
                ++stats.rejected_token;
                return false;
            }

            // ③ 先入队。被拒时**什么都不变**。
            if (!retirement->Enqueue(payload, nullptr, DestroyPayload, token, reason))
            {
                ++stats.retire_rejected;
                ++stats.rejected_queue;
                return false;
            }

            // ④ 入队成功后才失效身份。此处失败属于「状态被并发破坏」，
            //    按 fail-closed 记账（正常单线程契约下不可达）。
            if (slots->Release(handle) != payload)
            {
                ++stats.retire_rejected;
                ++stats.rejected_stale;
                return false;
            }

            ++stats.retired;
            return true;
        }

        /// 泵一次：只销毁已证明完成的载荷。返回本次销毁数。
        int Pump(const SubmissionCompletionOracle *oracle)
        {
            const uint64 before = retirement->GetStats().total_released;
            retirement->Pump(oracle);
            const uint64 after = retirement->GetStats().total_released;

            const uint64 destroyed = after - before;
            stats.destroyed += destroyed;

            return static_cast<int>(destroyed);
        }

        Stats GetStats() const
        {
            Stats snapshot = stats;
            snapshot.live = slots->GetStats().live_count;
            return snapshot;
        }

        /// 仍在等待完成证明的载荷数
        uint32 PendingRetirementCount() const { return retirement->PendingCount(); }
    };
}//namespace hgl::graph
