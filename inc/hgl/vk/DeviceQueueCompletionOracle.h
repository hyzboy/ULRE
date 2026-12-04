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
 * 本头文件不属于 `hgl/core`：它显式依赖 Vulkan 队列身份，只给渲染侧使用。
 */

#include <hgl/vk/DeferredRetirementQueue.h>
#include <hgl/vk/VKQueue.h>

namespace hgl::graph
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
}//namespace hgl::graph
