#pragma once

/**
 * DeviceQueueCompletionOracle —— `DeferredRetirementQueue` 的生产判定器。
 *
 * R3 `rh3-completion-query`：判定**只走结构化 query/evidence**，
 * 已证明水位不再是独立的放行通道。映射如下（每一支都必须可辩护）：
 *
 *   来源为空 / token 无效                             ⇒ Unknown
 *   队列身份或设备代际不符                             ⇒ Unknown（不是本队列的证据）
 *   环已注销 / tracker 缺失                            ⇒ Unknown（fail-closed）
 *   QueryToken == Complete                            ⇒ Complete
 *   QueryToken == Pending                             ⇒ Pending
 *   QueryToken == DeviceLost / Error                  ⇒ Unknown（保留，绝不猜完成）
 *   QueryToken == Invalid 且结构校验不成立             ⇒ Unknown（伪造 token，永不释放）
 *   QueryToken == Invalid 且结构成立且水位覆盖该序号   ⇒ Complete（记录已被证明后回收）
 *   其余                                               ⇒ Unknown
 *
 * 为什么水位仍然需要保留：`RecycleRingHead` 只在记录取得完成证明后才回收队首，
 * 回收之后 `QueryToken` 找不到记录只能返回 `Invalid`。若把 `Invalid` 一律当作
 * 不可判定，真实完成的提交会永远留在退役队列里（P3-2 真机用例的永不回收缺陷）。
 *
 * 为什么水位不再能绕过校验：水位是**纯序号量**，不校验槽位同余、序号范围与记录身份。
 * 旧实现先比水位再查 token，于是一个伪造的低 serial / 错配 fence 槽位就能被判为
 * Complete 并触发释放。现在水位只在 `QueryToken` 判定 `Invalid` **之后**、
 * 且 `ValidateTokenStructure` 确认该 token 结构仍然成立时才被采信。
 *
 * 不取证据租约的理由：完成证明是单调的（一旦证明就不会回退），
 * 判定与释放回调之间记录被回收不会让结论失效；租约反而会阻塞环回收。
 *
 * R3 `rh3-multi-queue`：`MultiQueueCompletionOracle` 把上面这套单队列判定
 * 按**真实 wrapper 身份**路由到多个队列，供 graphics/compute/upload 共用一个
 * 退役队列（或一个 `ResourceRetirementRing` 名下有多条队列的提交）时收敛。
 * 单队列判定器本身不变，多队列判定器不复制任何判定逻辑。
 *
 * R11 `rh11-gpu-geometry`：`TrackerCompletionOracle` 再把同一套单队列判定按
 * **凭据自带的环身份**路由到设备级 `SubmissionTracker`。多队列判定器要求逐个
 * 登记 wrapper，而 `Device::CreateQueue` 不追踪 wrapper，调用方无法枚举
 * 全部队列；设备级判定器因此是「覆盖本设备全部在册环」的唯一可行装配方式。
 * 三者共用同一份判定逻辑，fail-closed 口径完全一致。
 *
 * 本头文件不属于 `hgl/core`：它显式依赖 Vulkan 队列身份，只给渲染侧使用。
 */

#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class DeviceQueueCompletionOracle final : public SubmissionCompletionOracle
    {
    private:

        const ISubmissionQuerySource *source = nullptr;

    public:

        explicit DeviceQueueCompletionOracle(const ISubmissionQuerySource *query_source)
            : source(query_source) {}

        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            if (!source || !token.IsValid())
                return SubmissionCompletion::Unknown;

            // 身份不符 ⇒ 这个 token 不是本队列发出的证据。不能当 Pending 等：
            // 它永远不会在本队列的水位里出现，等下去就是永久泄漏。
            if (token.queue_instance != source->GetInstanceId()
                || token.device_generation != source->GetDeviceGeneration())
                return SubmissionCompletion::Unknown;

            SubmissionTracker *tracker = source->GetSubmissionTracker();

            // 环已注销 / 无权威 ⇒ fail-closed，不声称任何完成事实。
            // 两侧都查：wrapper 自己的在册标志，以及 tracker 里该身份是否仍在册。
            // 记录与 fence 在注销后仍保活（QueryToken 依然可判定），
            // 但「wrapper 已经没了」这件事必须让退役判定停下来。
            if (!source->IsRingRegistered() || tracker == nullptr
                || !tracker->IsRingRegistered(source->GetInstanceId()))
                return SubmissionCompletion::Unknown;

            // 结构化查询：身份/代际/槽位范围/序号范围/槽位同余/记录存活/
            // 设备丢失/放弃记录全部由 tracker 在同一把锁内判定。
            const SubmissionQueryResult verdict = tracker->QueryToken(token);

            switch (verdict)
            {
                case SubmissionQueryResult::Complete:
                    return SubmissionCompletion::Complete;

                case SubmissionQueryResult::Pending:
                    return SubmissionCompletion::Pending;

                case SubmissionQueryResult::Invalid:
                    break;      // 伪造 或 记录已回收：下面分辨

                default:
                    return SubmissionCompletion::Unknown;   // DeviceLost / Error
            }

            // 结构不成立 ⇒ 不可能是本环真实发出过的凭据（伪造低 serial / 错配槽位）。
            // 绝不放行，也绝不让水位替它背书。
            if (!tracker->ValidateTokenStructure(token))
                return SubmissionCompletion::Unknown;

            // 结构成立却查不到记录 ⇒ 只可能是队首取得证明后被回收。
            // 仍要求已证明水位覆盖该序号，双条件同时成立才释放。
            const uint64_t proven = tracker->GetProvenCompletedSerial(source->GetInstanceId());

            if (proven != 0 && token.submit_serial <= proven)
                return SubmissionCompletion::Complete;

            return SubmissionCompletion::Unknown;
        }
    };

    /// 多队列判定器的来源上限（与 `kResourceUseSetMaxGroup` 同口径，定长零堆）。
    constexpr uint32_t kCompletionOracleMaxQueues = 8u;

    /**
     * 多物理队列 / 多 wrapper 的完成判定器（R3 `rh3-multi-queue`）。
     *
     * 为什么需要它：`DeviceQueueCompletionOracle` 只绑定一个来源，对**别的队列**
     * 发出的 token 一律返回 `Unknown`（这是正确的 fail-closed）。但一个
     * `DeferredRetirementQueue` 可以被多条队列共用——`ResourceRetirementRing::Pump`
     * 就是多个环共享一个退役队列、各按 owner 过滤。此时若只喂一个单队列判定器，
     * 其余队列的记录会永远停在 `Unknown`：既不释放也不报错，表现为静默泄漏。
     *
     * 路由规则（唯一一条）：按 `token.queue_instance` 找到**身份相等**的来源，
     * 然后把 token 原样交给该来源的单队列判定器。因此：
     *
     *   - 绝不跨队列比较 `submit_serial`：序号只在它自己的环里有意义。
     *     两条队列的首次提交都是 serial=1，先完成的那条不得替另一条背书。
     *   - 身份是 **wrapper**（`Queue::instance_id`），不是 `VkQueue`。
     *     同一物理队列上的多个 wrapper 各有独立的环与序号域，必须分别登记；
     *     去重也按 wrapper 身份，不按物理句柄。
     *   - 未登记的身份 ⇒ `Unknown`（保留，绝不猜完成），与单队列口径一致。
     *   - 登记了但环已注销 / 设备丢失 / token 伪造 ⇒ 仍由单队列判定器拒绝，
     *     多队列层不放宽任何一条结构校验。
     *
     * 生命周期约束：来源指针必须在登记期间一直有效。wrapper 销毁前必须先
     * `Remove`（或先销毁本判定器）。`~Queue` 会注销环，此后即便指针仍
     * 可读，单队列判定器也会因在册标志为假而返回 `Unknown`——但指针本身
     * 悬垂是未定义行为，不能依赖那一层兜底。
     *
     * 线程模型：`Add` / `Remove` 与 `Query` 不得并发（登记在所有者线程上完成，
     * 与单队列判定器的构造同一约定）。`Query` 本身只读，可多线程并发调用。
     *
     * 零堆：定长指针数组，可栈构造；每次 `Query` 只在栈上临时构造一个
     * 单指针的单队列判定器，不分配、不复制判定逻辑。
     */
    class MultiQueueCompletionOracle final : public SubmissionCompletionOracle
    {
    private:

        const ISubmissionQuerySource *sources[kCompletionOracleMaxQueues] = {};
        uint32_t count = 0;

    public:

        MultiQueueCompletionOracle() = default;

        /**
         * 登记一个来源。失败（返回 false）的情形：
         * 空指针 / 身份为 0（不可能是有效 token 的队列）/ 身份重复 / 容量已满。
         * 重复登记同一个 wrapper 被拒，避免同身份两条路由互相遮蔽。
         */
        bool Add(const ISubmissionQuerySource *source)
        {
            if (source == nullptr)
                return false;

            const uint64_t id = source->GetInstanceId();
            if (id == 0u)
                return false;

            for (uint32_t i = 0; i < count; ++i)
            {
                if (sources[i]->GetInstanceId() == id)
                    return false;
            }

            if (count >= kCompletionOracleMaxQueues)
                return false;

            sources[count++] = source;
            return true;
        }

        /// 注销一个来源（按指针身份）。此后该队列的 token 一律 `Unknown`。
        bool Remove(const ISubmissionQuerySource *source)
        {
            if (source == nullptr)
                return false;

            for (uint32_t i = 0; i < count; ++i)
            {
                if (sources[i] != source)
                    continue;

                for (uint32_t k = i + 1; k < count; ++k)
                    sources[k - 1] = sources[k];

                sources[--count] = nullptr;
                return true;
            }

            return false;
        }

        /// 一次性摘掉全部来源指针（R3-E）。
        ///
        /// 为什么需要：来源是 `Queue` wrapper 的裸观察指针，wrapper 先于
        /// oracle 析构时 `Query` 会解引用悬垂指针。关闭贡献者需要在自己的
        /// `ContributorStopProducers` 里用**一次有界调用**交出全部来源，而不是
        /// 逐个 `Remove`（那要求它记住自己登记过哪些）。
        ///
        /// 幂等；清空后 `GetCount()==0`，任何 token 都路由不到来源 ⇒ 一律 `Unknown`，
        /// 退休队列据此保活记录，绝不伪造完成。
        void Clear()
        {
            for (uint32_t i = 0; i < count; ++i)
                sources[i] = nullptr;
            count = 0;
        }

        uint32_t GetCount() const { return count; }

        /// 诊断：该 wrapper 身份是否已登记。
        bool Contains(const uint64_t queue_instance) const
        {
            if (queue_instance == 0u)
                return false;

            for (uint32_t i = 0; i < count; ++i)
            {
                if (sources[i]->GetInstanceId() == queue_instance)
                    return true;
            }

            return false;
        }

        /// 诊断：按登记顺序取来源；越界返回 nullptr。
        const ISubmissionQuerySource *GetSource(const uint32_t index) const
        {
            return index < count ? sources[index] : nullptr;
        }

        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            if (!token.IsValid())
                return SubmissionCompletion::Unknown;

            // 先按身份路由，再谈序号：跨队列的 serial 不可比。
            for (uint32_t i = 0; i < count; ++i)
            {
                if (sources[i]->GetInstanceId() != token.queue_instance)
                    continue;

                // 判定逻辑完全复用单队列实现（栈上临时对象，零分配）。
                const DeviceQueueCompletionOracle single(sources[i]);
                return single.Query(token);
            }

            // 身份不在本判定器的证据集合里 ⇒ 无法证明，保留。
            return SubmissionCompletion::Unknown;
        }
    };

    /**
     * 设备级完成判定器（R11 `rh11-gpu-geometry`）。
     *
     * 为什么需要它：`MultiQueueCompletionOracle` 要求调用方**逐个登记 wrapper**，
     * 而 `Device::CreateQueue` 刻意不追踪 wrapper（同一 `VkQueue` 上可以有
     * 任意多个 wrapper，所有权归调用方），上下文因此无法枚举「本设备的全部队列」。
     * 只登记上传队列时，渲染目标队列 / 读回队列 / 调用方自建队列发出的凭据一律
     * `Unknown`：既不释放也不报错，表现为静默泄漏。而
     * `GraphicsContext::DispatchCredentialRetires` 受理的恰恰是渲染目标队列的凭据，
     * 两条退休泵却只认识上传队列——派发与兑现的队列集合不一致。
     *
     * 为什么可以按设备判定：`SubmissionTracker` 是**设备级**权威，环以
     * `token.queue_instance` 为键登记（`Queue` 构造时 `RegisterRing(instance_id,...)`），
     * 所以凭据自带的环身份就足以定位权威记录，不必持有 wrapper 指针。
     *
     * 判定口径与单队列完全一致（复用 `DeviceQueueCompletionOracle`，不复制逻辑）：
     *
     *   - 环不在册（wrapper 已析构 / 从未注册成功）⇒ `Unknown`，绝不猜完成；
     *   - 代际不符 / 槽位错配 / 伪造序号 ⇒ 仍由 tracker 的结构校验拒绝；
     *   - 绝不跨环比较 `submit_serial`：`QueryToken` 按凭据自己的环路由。
     *
     * 生命周期：只持设备级 tracker（寿命覆盖全部 wrapper），**不持任何 wrapper
     * 指针**，因此没有 `MultiQueueCompletionOracle` 那条「登记期间来源必须一直
     * 有效」的约束，也不需要在 wrapper 析构前 `Remove`。
     *
     * 零堆：`Query` 只在栈上临时构造一个环来源与一个单队列判定器。
     */
    class TrackerCompletionOracle final : public SubmissionCompletionOracle
    {
    private:

        SubmissionTracker *tracker = nullptr;

        /// 按凭据自带的环身份现场绑定的查询来源；四个方法都返回实时状态，不做快照。
        struct RingQuerySource final : public ISubmissionQuerySource
        {
        private:

            SubmissionTracker *tracker;
            uint64_t ring_id;

        public:

            RingQuerySource(SubmissionTracker *submission_tracker, const uint64_t id)
                : tracker(submission_tracker), ring_id(id) {}

            uint64_t GetInstanceId() const override { return ring_id; }
            uint64_t GetDeviceGeneration() const override { return tracker->GetDeviceGeneration(); }
            bool IsRingRegistered() const override { return tracker->IsRingRegistered(ring_id); }
            SubmissionTracker *GetSubmissionTracker() const override { return tracker; }
        };

    public:

        explicit TrackerCompletionOracle(SubmissionTracker *submission_tracker)
            : tracker(submission_tracker) {}

        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            if (tracker == nullptr || !token.IsValid())
                return SubmissionCompletion::Unknown;

            const RingQuerySource source(tracker, token.queue_instance);
            const DeviceQueueCompletionOracle single(&source);
            return single.Query(token);
        }
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
