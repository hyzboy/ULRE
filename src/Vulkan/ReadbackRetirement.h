#ifndef _HGL_READBACK_RETIREMENT_H_
#define _HGL_READBACK_RETIREMENT_H_

/* ============================================================================
 * ReadbackRetirement.h — rh6-readback 帧外读回资源的共享退休队列（内部头，不进公共区）
 *
 * 原来只服务纹理批量路径的"自持 fence 挂账"机制，改为托管提交 token 挂账，
 * 并让 buffer 同步路径的超时/丢失残局复用同一队列：
 *
 *  - 读回提交经 `VulkanDevice::GetReadbackQueue()` 的持久 `DeviceQueue` wrapper
 *    发出（`Submit(..., &token)`），完成判定不再靠调用方自持 `VkFence`；
 *  - 提交后未能同步证明完成的 (cmd, staging) 挂进本队列，由周期性收割
 *    （`RetirePendingReadbacks` 等调用点）在 token 证明完成（或设备丢失）后回收；
 *  - 队列有界：满了就当场丢弃最迟挂账者无法保证的残局（维持原实现的边界语义，
 *    背压检查在调用方，正常不会走到满队丢弃）。
 *
 * 完成判定语义：
 *  - `DeviceQueue::IsSubmissionComplete(token)`：环记录存活时探测 fence；
 *    记录已被轮转回收 ⇒ 被 GetProvenCompletedSerial 水位覆盖即完成；device lost ⇒ false。
 *  - device lost 场景单独判 `QueryToken==DeviceLost || IsDeviceLost()`：
 *    与旧实现"probe 返回 DEVICE_LOST 即回收"等价——GPU 停止访问内存后，
 *    在途资源销毁不会造成内存破坏。
 * ========================================================================== */

#include <hgl/sync/Mutex.h>
#include <hgl/vk/VKQueue.h>
#include <hgl/vk/VKSubmissionToken.h>
#include <hgl/vk/VKSubmissionTracker.h>
#include <hgl/vk/VKCommandBuffer.h>
#include <hgl/vk/buffer/DeviceBuffer.h>

namespace hgl::graph
{
    /// 一条待回收的读回资源（无 fence 字段：完成证据在 queue 的 tracker 里）。
    struct RetiredReadback
    {
        DeviceQueue       *queue   = nullptr;   ///< 发出货存的 wrapper（不持有所有权）
        GpuSubmissionToken token   {};          ///< 提交凭据
        TextureCmdBuffer  *cmd     = nullptr;
        DeviceBuffer      *staging = nullptr;
    };

    /// 队列容量：与纹理批量路径的背压阈值一致。
    constexpr uint32_t kMaxRetiredReadbacks = 8;

    struct ReadbackRetirementState
    {
        hgl::Mutex      lock;
        RetiredReadback entries[kMaxRetiredReadbacks];
        uint32_t        count = 0;
    };

    inline ReadbackRetirementState &ReadbackRetirement()
    {
        static ReadbackRetirementState state;
        return state;
    }

    /// token 是否已可证明安全回收（完成 / 设备丢失 / 证据链缺失时的兜底）。
    inline bool ReadbackRetirementReclaimable(const RetiredReadback &e)
    {
        if(!e.queue)
            return true;    // 从未挂上托管提交：无在途引用，可直接回收

        if(e.queue->IsSubmissionComplete(e.token))
            return true;

        SubmissionTracker *tracker = e.queue->GetSubmissionTracker();
        if(tracker && tracker->QueryToken(e.token) == SubmissionQueryResult::DeviceLost)
            return true;
        if(e.queue->IsDeviceLost())
            return true;

        return false;
    }

    /// 把一组"提交后未能同步证明完成"的读回资源挂进退休队列。
    /// 队列满时当场丢弃（与旧实现一致；正常由调用方背压避免）。
    inline void RetireReadbackResources(DeviceQueue *queue, const GpuSubmissionToken &token,
                                        TextureCmdBuffer *cmd, DeviceBuffer *staging)
    {
        auto &state = ReadbackRetirement();
        MutexLock lock(&state.lock);
        if(state.count < kMaxRetiredReadbacks)
        {
            auto &slot = state.entries[state.count++];
            slot.queue = queue;
            slot.token = token;
            slot.cmd = cmd;
            slot.staging = staging;
            return;
        }

        delete cmd;
        delete staging;
    }

    /// 收割所有已证明可回收的条目，返回本次释放数量。紧凑移除保持挂账顺序。
    inline uint32_t HarvestRetiredReadbacks()
    {
        auto &state = ReadbackRetirement();
        MutexLock lock(&state.lock);
        uint32_t released = 0;
        for(uint32_t i = 0; i < state.count;)
        {
            if(!ReadbackRetirementReclaimable(state.entries[i]))
            {
                ++i;
                continue;
            }

            delete state.entries[i].cmd;
            delete state.entries[i].staging;
            state.entries[i] = state.entries[--state.count];
            ++released;
        }
        return released;
    }

    /// 当前挂账数量（供背压判断）。
    inline uint32_t CountRetiredReadbacks()
    {
        auto &state = ReadbackRetirement();
        MutexLock lock(&state.lock);
        return state.count;
    }

    /// 设备关闭路径专用：此刻 GPU 不再运行（设备即将销毁），所有残局挂账直接释放，
    /// 避免 Failed/Unknown 提交的 Invalid token 条目（无法证明完成）滞留成关闭期泄漏，
    /// 也避免条目持有的 queue 指针在 wrapper 删除后悬空。必须在 delete 读回 wrapper 之前调用。
    inline uint32_t DiscardAllRetiredReadbacks()
    {
        auto &state = ReadbackRetirement();
        MutexLock lock(&state.lock);
        uint32_t released = 0;
        for(uint32_t i = 0; i < state.count; ++i)
        {
            delete state.entries[i].cmd;
            delete state.entries[i].staging;
            state.entries[i] = RetiredReadback{};
            ++released;
        }
        state.count = 0;
        return released;
    }
}

#endif
