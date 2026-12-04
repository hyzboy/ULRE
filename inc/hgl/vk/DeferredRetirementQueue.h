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
            uint64 unknown_kept      = 0;   ///< 因 Unknown 而保留的次数（累计）
        };

    private:

        ValueArray<Record> records;
        Stats              stats;

    public:

        DeferredRetirementQueue() = default;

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
         * 返回本次释放数。
         */
        int Pump(const SubmissionCompletionOracle *oracle)
        {
            stats.released_last_pump = 0;

            if (!oracle || records.IsEmpty())
            {
                stats.pending_count = static_cast<uint32>(records.GetCount());
                return 0;
            }

            int released = 0;

            // 倒序 + DeleteSwap：被换到当前位置的条目只是延后一轮，不会被跳过。
            for (int i = records.GetCount() - 1; i >= 0; --i)
            {
                const Record &record = records[i];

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

            stats.pending_count = static_cast<uint32>(records.GetCount());
            stats.released_last_pump = static_cast<uint64>(released);

            return released;
        }

        /// 当前待释放记录数
        uint32 PendingCount() const { return static_cast<uint32>(records.GetCount()); }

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
         */
        void Drain(ValueArray<Record> &out)
        {
            for (int i = 0; i < records.GetCount(); ++i)
                out.Add(records[i]);

            records.Clear();
            stats.pending_count = 0;
        }
    };
}//namespace hgl::graph
