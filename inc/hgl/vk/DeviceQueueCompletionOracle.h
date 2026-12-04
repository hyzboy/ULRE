#pragma once

/**
 * DeviceQueueCompletionOracle —— `DeferredRetirementQueue` 的生产判定器。
 *
 * 只做一件映射，且每一支都必须是**可辩护**的：
 *
 *   token 无效 / 队列为空                              ⇒ Unknown
 *   token 的队列身份或设备代际与本队列不符              ⇒ Unknown（不是本队列的证据）
 *   token.submit_serial <= GetProvenCompletedSerial()  ⇒ Complete（已证明水位）
 *   IsSubmissionComplete(token)                        ⇒ Complete（该次提交的完成证明）
 *   其余                                                ⇒ Pending
 *
 * 为什么**两条**完成证据都要认：
 * - `GetProvenCompletedSerial()` 是引擎已经**证明**过的回收水位（R5-a 口径），
 *   语义正好是「可回收的 completed_epoch」；但它依赖 tracker 被显式推进，
 *   在没有任何等待/查询发生的帧里可能仍为 0；
 * - `IsSubmissionComplete(token)` 直接回答「这一次提交完成了吗」，并自带
 *   身份/序号/槽位校验与 fence 环复用判据。
 *
 * 只用前者会出现「水位从未推进 ⇒ 永远 Pending ⇒ 永不回收」（P3-2 真机用例发现的
 * 真实缺陷）；只用后者会丢掉「已证明水位」这个更强的语义。两者取并集，
 * 任一条给出完成都必须成立；**任一条都给不出 ⇒ Pending，绝不猜完成**。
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

        const DeviceQueue *queue = nullptr;

    public:

        explicit DeviceQueueCompletionOracle(const DeviceQueue *device_queue)
            : queue(device_queue) {}

        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            if (!queue || !token.IsValid())
                return SubmissionCompletion::Unknown;

            // 身份不符 ⇒ 这个 token 不是本队列发出的证据。不能当 Pending 等：
            // 它永远不会在本队列的水位里出现，等下去就是永久泄漏。
            if (token.queue_instance != queue->GetInstanceId()
                || token.device_generation != queue->GetDeviceGeneration())
                return SubmissionCompletion::Unknown;

            const uint64 proven = queue->GetProvenCompletedSerial();

            // 已证明水位：只有 proven 非 0 时才采信（0 = 尚未证明任何完成事实，
            // 不能把"序号 <= 0"误判成完成）。
            if (proven != 0 && token.submit_serial <= proven)
                return SubmissionCompletion::Complete;

            // 单次提交的完成证明（自带身份/序号/槽位校验与环复用判据）。
            if (queue->IsSubmissionComplete(token))
                return SubmissionCompletion::Complete;

            return SubmissionCompletion::Pending;
        }
    };
}//namespace hgl::graph
