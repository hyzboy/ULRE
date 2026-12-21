#pragma once

/**
 * DeferredRetirementQueue —— 基于真实提交凭据的**延迟退役**队列。
 *
 * 解决的问题：句柄化让 CPU 侧身份可以立即失效（`GenerationalSlotMap::Release`），
 * 但**物理回收**不能跟着立即发生 —— 资源可能仍被上一帧已提交、尚未完成的 GPU
 * 命令引用。立刻析构就是 UAF。
 *
 * 本类的全部价值在于一条纪律：
 *
 *     **只有 `SubmissionCompletion::Complete` 才允许释放；其余一律保留。**
 *
 * 三态映射：
 *   Complete  已证明完成（队列侧给了可验证的水位）  ⇒ 调用释放回调并出队
 *   Pending   可查询但未完成                        ⇒ 保留
 *   Unknown   无法判定（设备丢失 / 追踪器不可用 /
 *             记录已被冲刷 / token 无效）           ⇒ **保留并计数**，绝不猜
 *
 * 为什么 token 无效就直接拒绝入队：没有提交凭据就永远无法证明完成，
 * 收下它只会让队列里多一条永远放不出去的记录 —— 调用方应当在别处
 * （关闭静默点 / 进程退出）处理它，本类不假装能证明。
 *
 * 线程契约：主线程（录制期入队、帧末泵动）。
 */

#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/type/ValueArray.h>
#include <hgl/sync/Atomic.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    using hgl::ValueArray;

    /// 完成判定结果。注意 `Unknown` 与 `Pending` 都**不允许释放**，只是计数分开。
    enum class SubmissionCompletion : uint8
    {
        Pending = 0,
        Complete,
        Unknown,
    };

    /**
     * 提交完成判定器（设备侧实现）。
     *
     * 本类不依赖 `Queue` / `SubmissionTracker`，只依赖这一个抽象 ——
     * 这样退役逻辑可以在无设备的台架上被完整验证（P3-2）。
     */
    class SubmissionCompletionOracle
    {
    public:

        virtual ~SubmissionCompletionOracle() = default;

        virtual SubmissionCompletion Query(const GpuSubmissionToken &token) const = 0;
    };

    /// 释放回调：`owner` 是登记方（注册表/池），`payload` 是被延迟释放的实体。
    using DeferredReleaseFn = void (*)(void *owner, void *payload);

    class DeferredRetirementQueue
    {
    public:

        struct Record
        {
            void *              payload = nullptr;
            void *              owner   = nullptr;
            DeferredReleaseFn   release = nullptr;
            GpuSubmissionToken  token;
            const char *        reason  = nullptr;   ///< 诊断用；不拥有字面量之外的内存
        };

        struct Stats
        {
            uint32 pending_count     = 0;   ///< 当前待释放记录数
            uint64 total_enqueued    = 0;   ///< 历史入队成功数
            uint64 total_released    = 0;   ///< 历史释放数
            uint64 released_last_pump= 0;   ///< 最近一次泵动的释放数
            uint64 rejected_no_token = 0;   ///< 因 token 无效被拒（永远无法证明完成）
            uint64 rejected_no_release = 0; ///< 因缺释放回调被拒
            uint64 rejected_capacity = 0;   ///< 预留容量失败（记录数组无法增长）
            uint64 rejected_reservation = 0;///< 预留票据无效/已消费/查无此票
            uint64 rejected_foreign_queue = 0;///< 票据由别的队列发出（拒绝且不作废）
            uint64 rejected_binding = 0;    ///< 票据绑定的资源与提交的资源不一致
            uint64 rejected_commit_injected = 0; ///< 测试注入的提交违约（票据与容量均保留）
            uint64 unknown_kept      = 0;   ///< 因 Unknown 而保留的次数（累计）
        };

        /**
         * 不可复制的预留票据（rh2-retire-reserve）。
         *
         * 用计数代替票据时，任何调用者都能「借」别人的预留去提交自己的载荷。
         * 票据把预留言明绑定到一次提交：不可复制、移动后源失效、只能消费一次。
         *
         * 票据同时绑定**队列身份**与**资源身份**：
         *  - 队列身份用递增序号而不是 `this` 地址 —— 同址重建的两个队列不得
         *    互相认领对方的票据（地址相同 ≠ 同一个队列）；
         *  - 资源身份是槽位 index/generation —— 拿 A 资源的预留去提交 B 资源
         *    的载荷必须被拒，否则「一次预留对应一次提交」就只是口号。
         */
        class RetirementReservation
        {
        private:

            uint64 queue_id            = 0;
            uint64 id                  = 0;
            uint32 resource_index      = 0;
            uint32 resource_generation = 0;

            friend class DeferredRetirementQueue;

        public:

            RetirementReservation() = default;

            RetirementReservation(const RetirementReservation &) = delete;
            RetirementReservation &operator=(const RetirementReservation &) = delete;

            RetirementReservation(RetirementReservation &&other) noexcept
                : queue_id(other.queue_id), id(other.id),
                  resource_index(other.resource_index),
                  resource_generation(other.resource_generation)
            {
                other.Reset();
            }

            /**
             * 移动赋值 = **交换**，不是覆盖。
             *
             * 覆盖会把目标原有的票据静默丢弃：那张预留再也无人能取消，容量永久
             * 泄漏。交换让旧票据转交给源，调用方仍有机会取消它。
             */
            RetirementReservation &operator=(RetirementReservation &&other) noexcept
            {
                if (this == &other)
                    return *this;

                const uint64 old_queue_id            = queue_id;
                const uint64 old_id                  = id;
                const uint32 old_resource_index      = resource_index;
                const uint32 old_resource_generation = resource_generation;

                queue_id            = other.queue_id;
                id                  = other.id;
                resource_index      = other.resource_index;
                resource_generation = other.resource_generation;

                other.queue_id            = old_queue_id;
                other.id                  = old_id;
                other.resource_index      = old_resource_index;
                other.resource_generation = old_resource_generation;

                return *this;
            }

            bool IsValid() const noexcept { return id != 0; }
            uint64 Id() const noexcept { return id; }
            uint64 QueueId() const noexcept { return queue_id; }
            uint32 ResourceIndex() const noexcept { return resource_index; }
            uint32 ResourceGeneration() const noexcept { return resource_generation; }

            void Reset() noexcept
            {
                queue_id            = 0;
                id                  = 0;
                resource_index      = 0;
                resource_generation = 0;
            }
        };

    private:

        /// 稳定队列身份：递增序号而不是 `this` 地址（同址重建不得互相认领票据）。
        const uint64 queue_id;

        static uint64 NextQueueId() noexcept
        {
            static atom_uint64 counter {1};
            return counter.fetch_add(1);
        }

        ValueArray<Record> records;
        Stats              stats;

        /// 票据式预留：本队列发出的未消费票据 ID。
        ValueArray<uint64> active_reservations;
        uint64             next_reservation_id = 1;

        /// 查找一张本队列发出且未消费的票据；返回下标，查无返回 -1。
        /// **不消费、不作废** —— 消费只发生在记录确实落地之后。
        int FindActiveReservation(const uint64 id) const noexcept
        {
            for (int i = 0; i < active_reservations.GetCount(); ++i)
                if (active_reservations[i] == id)
                    return i;

            return -1;
        }

        /// 泵动期间的重入计数：回调里再调用 Pump 时**延后**到外层循环，
        /// 而不是在正在被删除元素的数组上再开一次迭代。
        bool pumping = false;

        /// 测试用：让 `Reserve` 失败（真实 OOM 无法稳定触发）。
        bool inject_reserve_failure = false;

        /// 测试用：让 `CommitReservation` 在票据校验通过后违约返回 false。
        /// 提交按设计不分配、不普通失败；本钩子只用于验证调用方的兜底路径。
        bool inject_commit_failure = false;

    public:

        DeferredRetirementQueue() : queue_id(NextQueueId()) {}

        DeferredRetirementQueue(const DeferredRetirementQueue &) = delete;
        DeferredRetirementQueue &operator=(const DeferredRetirementQueue &) = delete;

        /// 本队列的稳定身份（诊断/测试：同址重建必须得到不同值）。
        uint64 QueueId() const noexcept { return queue_id; }

        /// 已预留但尚未提交的数量（诊断/对账用）。
        uint32 ReservedCount() const noexcept
        {
            return static_cast<uint32>(active_reservations.GetCount());
        }

        /**
         * 票据式预留：返回不可复制、绑定队列与资源的预留票据。
         *
         * 这是「先准备、后变更」事务的队列侧一半：退役流程必须先拿到预留，
         * 才能去让句柄失效；预留失败 ⇒ 资源仍是 Alive、所有权不变。
         *
         * 计数式预留已删除 —— 计数无法回答「哪一次预留」，任何调用者都能借
         * 别人的预留提交自己的载荷。
         */
        bool Reserve(RetirementReservation &out_reservation,
                     const uint32 resource_index, const uint32 resource_generation) noexcept
        {
            out_reservation.Reset();

            try
            {
                if (inject_reserve_failure)
                    throw int(0);

                records.Reserve(records.GetCount() + ReservedCount() + 1);
                active_reservations.Reserve(active_reservations.GetCount() + 1);
                active_reservations.Add(next_reservation_id);   // 容量已预留：不应抛异常
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return false;
            }

            out_reservation.queue_id            = queue_id;
            out_reservation.id                  = next_reservation_id++;
            out_reservation.resource_index      = resource_index;
            out_reservation.resource_generation = resource_generation;

            return true;
        }

        /**
         * 票据式取消：票据作废，容量归还。
         *
         * 外来队列的票据**拒绝且不作废** —— 作废别人手里的票据等于替别人回滚。
         */
        bool CancelReservation(RetirementReservation &reservation) noexcept
        {
            if (!reservation.IsValid())
            {
                ++stats.rejected_reservation;
                return false;
            }

            if (reservation.queue_id != queue_id)
            {
                ++stats.rejected_foreign_queue;
                return false;
            }

            const int slot = FindActiveReservation(reservation.id);

            if (slot < 0)
            {
                ++stats.rejected_reservation;
                return false;
            }

            active_reservations.Delete(slot);
            reservation.Reset();
            return true;
        }

        /**
         * 票据式提交：必须带回本队列发出、绑定同一资源、且未消费的票据。
         *
         * 顺序纪律：**先落地记录，再消费票据**。反过来时 `records.Add` 一旦
         * 抛出，票据已作废而记录没入队 —— 那份容量就永久消失了。
         * 任何拒绝路径都不消费、不作废票据，调用方仍可取消它归还容量。
         */
        bool CommitReservation(RetirementReservation &reservation,
                               const uint32 resource_index, const uint32 resource_generation,
                               void *payload, void *owner, DeferredReleaseFn release,
                               const GpuSubmissionToken &token,
                               const char *reason = nullptr) noexcept
        {
            if (!payload || !release || !token.IsValid())
            {
                ++stats.rejected_capacity;
                return false;
            }

            if (!reservation.IsValid())
            {
                ++stats.rejected_reservation;
                return false;
            }

            if (reservation.queue_id != queue_id)
            {
                ++stats.rejected_foreign_queue;
                return false;
            }

            if (reservation.resource_index != resource_index ||
                reservation.resource_generation != resource_generation)
            {
                ++stats.rejected_binding;
                return false;
            }

            const int slot = FindActiveReservation(reservation.id);

            if (slot < 0)
            {
                ++stats.rejected_reservation;
                return false;
            }

            if (inject_commit_failure)
            {
                // 违约也必须是可归因的拒绝：票据与容量原样保留，调用方负责取消。
                ++stats.rejected_commit_injected;
                return false;
            }

            Record record;
            record.payload = payload;
            record.owner   = owner;
            record.release = release;
            record.token   = token;
            record.reason  = reason;

            try
            {
                records.Add(record);   // 容量已预留：不应抛异常
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return false;
            }

            active_reservations.Delete(slot);
            reservation.Reset();

            ++stats.total_enqueued;
            stats.pending_count = static_cast<uint32>(records.GetCount());

            return true;
        }

        /// 测试专用：让后续 `Reserve` 失败。
        void SetReserveFailureForTesting(const bool enabled) noexcept
        {
            inject_reserve_failure = enabled;
        }

        /// 测试专用：让后续 `CommitReservation` 在校验通过后违约失败。
        /// 与 `SetReserveFailureForTesting` 相互独立：预留成功不代表提交成功。
        void SetCommitFailureForTesting(const bool enabled) noexcept
        {
            inject_commit_failure = enabled;
        }

    public:

        /**
         * 入队。拒绝的情况：
         *  - `payload` 为空 / `release` 为空（无事可做 / 无法释放）；
         *  - `token` 无效（**永远无法证明完成**，收下等于假装能证明）。
         * 被拒时统计 +1 并返回 false，调用方必须自己处置该资源（通常是关闭静默点）。
         */
        bool Enqueue(void *payload, void *owner, DeferredReleaseFn release,
                     const GpuSubmissionToken &token, const char *reason = nullptr)
        {
            if (!payload || !release)
            {
                ++stats.rejected_no_release;
                return false;
            }

            if (!token.IsValid())
            {
                // 没有凭据 ⇒ 不存在可判定的完成水位。fail-closed。
                ++stats.rejected_no_token;
                return false;
            }

            Record record;
            record.payload = payload;
            record.owner   = owner;
            record.release = release;
            record.token   = token;
            record.reason  = reason;

            records.Add(record);

            ++stats.total_enqueued;
            stats.pending_count = static_cast<uint32>(records.GetCount());

            return true;
        }

        /**
         * 泵一次：只释放已**证明完成**的条目。
         *
         * `oracle == nullptr` ⇒ 没有任何判定依据 ⇒ 全部保留（返回 0）。
         *
         * @param owner_filter 非空时只处理 `owner == owner_filter` 的记录，
         *        返回的也是该来源的释放数 —— 共享队列时每个环只能统计自己的。
         * @return 本次释放数（已按 owner_filter 过滤）
         */
        int Pump(const SubmissionCompletionOracle *oracle,
                 const void *owner_filter = nullptr)
        {
            stats.released_last_pump = 0;

            if (!oracle || records.IsEmpty())
            {
                stats.pending_count = static_cast<uint32>(records.GetCount());
                return 0;
            }

            // 重入：回调里再次 Pump ⇒ 直接返回 0，由外层循环继续处理剩余记录。
            // 否则在 DeleteSwap 正在改写的数组上再开一次倒序迭代会漏项/越界。
            if (pumping)
                return 0;

            pumping = true;

            int released = 0;

            // 倒序 + DeleteSwap：被换到当前位置的条目只是延后一轮，不会被跳过。
            for (int i = records.GetCount() - 1; i >= 0; --i)
            {
                // 先拷贝再判定：`Query` 与释放回调都是虚回调，可能反过来入队/预留
                // 而让记录表重分配。指向表内元素的引用（连同传给 `Query` 的 token
                // 实参）会在那一刻悬空，因此拷贝必须发生在任何回调之前。
                // 回调只会追加记录，下标 `i` 处的条目不会被搬走，DeleteSwap 仍准确。
                const Record copy = records[i];

                if (owner_filter && copy.owner != owner_filter)
                    continue;

                switch (oracle->Query(copy.token))
                {
                    case SubmissionCompletion::Complete:
                    {
                        records.DeleteSwap(i);

                        copy.release(copy.owner, copy.payload);

                        ++released;
                        ++stats.total_released;
                        break;
                    }

                    case SubmissionCompletion::Pending:
                        break;

                    case SubmissionCompletion::Unknown:
                        // 无法判定 ⇒ 保留 + 计数。设备丢失/记录冲刷都走这里。
                        ++stats.unknown_kept;
                        break;
                }
            }

            pumping = false;

            stats.pending_count = static_cast<uint32>(records.GetCount());
            stats.released_last_pump = static_cast<uint64>(released);

            return released;
        }

        /// 当前待释放记录数
        uint32 PendingCount() const { return static_cast<uint32>(records.GetCount()); }

        /// 指定来源的待释放记录数（共享队列时用）。
        uint32 PendingCount(const void *owner_filter) const
        {
            if (!owner_filter)
                return PendingCount();

            uint32 count = 0;
            for (int i = 0; i < records.GetCount(); ++i)
                if (records[i].owner == owner_filter)
                    ++count;

            return count;
        }

        /// 只读视图（关闭期对账 / 诊断）
        const ValueArray<Record> &GetRecords() const { return records; }

        Stats GetStats() const
        {
            Stats snapshot = stats;
            snapshot.pending_count = static_cast<uint32>(records.GetCount());
            return snapshot;
        }

        /**
         * 关闭期取出全部剩余记录**并清空队列**（不调用释放回调）。
         *
         * 用于「设备已证明静默」的关闭点：那时逐个回调没有意义，调用方按自己的
         * 销毁顺序统一处理。**未证明静默时不得调用** —— 那等于用关闭掩盖未知。
         *
         * @return false = 正在泵动中（不得在迭代期间清表）；调用方应在泵动结束后重试。
         */
        bool Drain(ValueArray<Record> &out)
        {
            if (pumping)
                return false;

            for (int i = 0; i < records.GetCount(); ++i)
                out.Add(records[i]);

            records.Clear();
            stats.pending_count = 0;
            return true;
        }
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
