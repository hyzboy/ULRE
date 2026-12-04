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

#include <hgl/vk/VKSubmissionToken.h>
#include <hgl/type/ValueArray.h>

namespace hgl::graph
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
     * 本类不依赖 `DeviceQueue` / `SubmissionTracker`，只依赖这一个抽象 ——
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
            uint64 rejected_reservation = 0;///< 预留票据无效/已消费/不匹配
            uint64 unknown_kept      = 0;   ///< 因 Unknown 而保留的次数（累计）
        };

        /**
         * 不可复制的预留票据（rh2-retire-reserve）。
         *
         * 用计数代替票据时，任何调用者都能「借」别人的预留去提交自己的载荷。
         * 票据把预留言明绑定到一次提交：不可复制、移动后源失效、只能消费一次。
         */
        class RetirementReservation
        {
        private:

            uint64 id         = 0;
            uint32 generation = 0;

            friend class DeferredRetirementQueue;

        public:

            RetirementReservation() = default;

            RetirementReservation(const RetirementReservation &) = delete;
            RetirementReservation &operator=(const RetirementReservation &) = delete;

            RetirementReservation(RetirementReservation &&other) noexcept
                : id(other.id), generation(other.generation)
            {
                other.id         = 0;
                other.generation = 0;
            }

            RetirementReservation &operator=(RetirementReservation &&other) noexcept
            {
                if (this == &other)
                    return *this;

                id         = other.id;
                generation = other.generation;

                other.id         = 0;
                other.generation = 0;
                return *this;
            }

            bool IsValid() const noexcept { return id != 0; }
            uint64 Id() const noexcept { return id; }
            uint32 Generation() const noexcept { return generation; }

            void Reset() noexcept
            {
                id         = 0;
                generation = 0;
            }
        };

    private:

        ValueArray<Record> records;
        Stats              stats;

        /// 已预留但未提交的记录容量数（`Reserve → Commit/Cancel` 成对使用）。
        uint32 reserved = 0;

        /// 票据式预留：本队列发出的未消费票据 ID。
        ValueArray<uint64> active_reservations;
        uint64             next_reservation_id = 1;

        /// 消费一张票据：只有确实由本队列发出且未消费过的票据才返回 true。
        bool ConsumeReservation(RetirementReservation &reservation) noexcept
        {
            if (!reservation.IsValid())
                return false;

            for (int i = 0; i < active_reservations.GetCount(); ++i)
                if (active_reservations[i] == reservation.id)
                {
                    active_reservations.Delete(i);
                    reservation.Reset();
                    return true;
                }

            reservation.Reset();
            return false;
        }

        /// 泵动期间的重入计数：回调里再调用 Pump 时**延后**到外层循环，
        /// 而不是在正在被删除元素的数组上再开一次迭代。
        bool pumping = false;

        /// 测试用：让 `Reserve` 失败（真实 OOM 无法稳定触发）。
        bool inject_reserve_failure = false;

    public:

        DeferredRetirementQueue() = default;

        /**
         * 预留一条记录容量。成功后可保证 `CommitReservation` 不分配、不失败。
         *
         * 这是「先准备、后变更」事务的队列侧一半：退役流程必须先拿到预留，
         * 才能去让句柄失效；预留失败 ⇒ 资源仍是 Alive、所有权不变。
         */
        bool Reserve() noexcept
        {
            try
            {
                if (inject_reserve_failure)
                    throw int(0);

                records.Reserve(records.GetCount() + ReservedCount() + 1);
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return false;
            }

            ++reserved;
            return true;
        }

        /// 取消一次未使用的预留（准备阶段失败/回滚）。
        void CancelReservation() noexcept
        {
            if (reserved > 0)
                --reserved;
        }

        /// 已预留但尚未提交的数量（诊断/对账用）。
        uint32 ReservedCount() const noexcept
        {
            return reserved + static_cast<uint32>(active_reservations.GetCount());
        }

        /**
         * 票据式预留：返回不可复制的预留票据。
         *
         * 与计数式 `Reserve()` 并存：令牌路径让「哪一次预留」可判定，
         * 提交时必须带回同一张票据，不能拿别人的预留去提交另一个载荷。
         */
        bool Reserve(RetirementReservation &out_reservation) noexcept
        {
            out_reservation.Reset();

            try
            {
                if (inject_reserve_failure)
                    throw int(0);

                records.Reserve(records.GetCount() + ReservedCount() + 1);
                active_reservations.Reserve(active_reservations.GetCount() + 1);
            }
            catch (...)
            {
                ++stats.rejected_capacity;
                return false;
            }

            out_reservation.id         = next_reservation_id++;
            out_reservation.generation = static_cast<uint32>(out_reservation.id & 0xFFFFFFFFull);
            active_reservations.Add(out_reservation.id);

            return true;
        }

        /// 票据式取消：票据作废，容量归还；重复取消或无效票据被拒。
        bool CancelReservation(RetirementReservation &reservation) noexcept
        {
            if (!ConsumeReservation(reservation))
            {
                ++stats.rejected_reservation;
                return false;
            }

            return true;
        }

        /// 票据式提交：必须带回同一张票据；消费后票据失效（不能重复提交）。
        bool CommitReservation(RetirementReservation &reservation,
                               void *payload, void *owner, DeferredReleaseFn release,
                               const GpuSubmissionToken &token,
                               const char *reason = nullptr) noexcept
        {
            if (!payload || !release || !token.IsValid())
            {
                ++stats.rejected_capacity;
                return false;
            }

            if (!ConsumeReservation(reservation))
            {
                ++stats.rejected_reservation;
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

            ++stats.total_enqueued;
            stats.pending_count = static_cast<uint32>(records.GetCount());

            return true;
        }

        /// 测试专用：让后续 `Reserve` 失败。
        void SetReserveFailureForTesting(const bool enabled) noexcept
        {
            inject_reserve_failure = enabled;
        }

        /**
         * 提交一次预留：把记录并入队列。**不分配、不失败**（容量已预留）。
         *
         * @return false = 没有可用预留（调用方顺序错误）；此时记录未入队。
         */
        bool CommitReservation(void *payload, void *owner, DeferredReleaseFn release,
                               const GpuSubmissionToken &token,
                               const char *reason = nullptr) noexcept
        {
            if (reserved == 0 || !payload || !release || !token.IsValid())
            {
                ++stats.rejected_capacity;
                return false;
            }

            --reserved;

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

            ++stats.total_enqueued;
            stats.pending_count = static_cast<uint32>(records.GetCount());

            return true;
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
                const Record &record = records[i];

                if (owner_filter && record.owner != owner_filter)
                    continue;

                switch (oracle->Query(record.token))
                {
                    case SubmissionCompletion::Complete:
                    {
                        // 先拷贝再删表：释放回调可能反过来动本队列（重入），
                        // 因此不能持有指向表内元素的引用跨过回调。
                        const Record copy = record;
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
}//namespace hgl::graph
