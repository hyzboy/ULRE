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
         * @return false = 没有退役（句柄本就失效 / 无有效 token）⇒ 调用方仍持有载荷，
         *         必须自己处置；此时绝不允许假装已交给退役环。
         */
        bool Retire(const Handle handle, const GpuSubmissionToken &token,
                    const char *reason = nullptr)
        {
            Payload *payload = slots->Release(handle);
            if (!payload)
            {
                ++stats.retire_rejected;
                return false;
            }

            if (!retirement->Enqueue(payload, nullptr, DestroyPayload, token, reason))
            {
                // 队列拒收（通常是 token 无效）：句柄已经失效，但载荷没有被接管。
                // 这里不能"放回去"，也不能吞掉 —— 计入拒绝，由调用方按关闭点处置。
                ++stats.retire_rejected;
                return false;
            }

            --stats.live;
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
