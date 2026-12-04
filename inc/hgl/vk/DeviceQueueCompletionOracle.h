#pragma once

/**
 * DeviceQueueCompletionOracle —— `DeferredRetirementQueue` 的生产判定器。
 *
 * 只做一件映射，且每一支都必须是**可辩护**的：
 *
 *   token 无效 / 队列为空                              ⇒ Unknown
 *   token 的队列身份或设备代际与本队列不符              ⇒ Unknown（不是本队列的证据）
 *   token.submit_serial <= GetProvenCompletedSerial()  ⇒ Complete（已证明水位）
 *   其余                                                ⇒ Pending
 *
 * 为什么用 `GetProvenCompletedSerial()` 而不是 `IsSubmissionComplete()`：
 * 前者是引擎已经**证明**过的完成水位（R5-a 口径），语义就是「可回收的
 * completed_epoch」；后者回答的是「这一次提交是否完成」，两者在 fence 环刚复用的
 * 边界上可能给出不同答案，而回收必须用前者 —— 宁可多等一轮，不可提前释放。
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

            // proven == 0 = 没有任何已证明完成的事实（未注册环 / tracker 关闭 /
            // 设备丢失）⇒ 不能把"序号小于等于 0"误判成完成。
            if (proven == 0)
                return SubmissionCompletion::Unknown;

            if (token.submit_serial <= proven)
                return SubmissionCompletion::Complete;

            return SubmissionCompletion::Pending;
        }
    };
}//namespace hgl::graph
