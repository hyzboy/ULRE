#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKSubmissionToken.h>
#include<hgl/render/vulkan/VKSubmitResult.h>
#include<hgl/render/vulkan/VKSubmissionTracker.h>
#include<hgl/render/vulkan/VKFence.h>
#include<hgl/time/TimeConst.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
struct DeviceRuntimeState;

/**
 * 一次提交的等待/信号项。
 *
 * - 二进制信号量：`value` 必须为 0（WSI 的 acquire/present、上传/回读路径）
 * - timeline 信号量：`value` 表达时点，允许跨帧、多等待方、重复信号（A1/A7 的车道排序）
 * - `stage_mask`：等待项的等待阶段 / 信号项的可见阶段
 */
struct SemaphoreSubmit
{
    static constexpr VkPipelineStageFlags2 SwapchainAcquireStage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;

    Semaphore *             semaphore  = nullptr;
    uint64_t                value      = 0;
    VkPipelineStageFlags2   stage_mask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;

    /// 等待项：默认等待「片元/计算」阶段（上传/回读等数据依赖）
    static SemaphoreSubmit Wait(Semaphore *s,const uint64_t v=0,
                                const VkPipelineStageFlags2 m=VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT|VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT)
    {
        return SemaphoreSubmit{s,v,m};
    }

    /// 等待项：交换链图像可用（COLOR_ATTACHMENT_OUTPUT）
    static SemaphoreSubmit WaitImage(Semaphore *s)
    {
        return SemaphoreSubmit{s,0,SwapchainAcquireStage};
    }

    /// 信号项：默认全部命令完成后可见
    static SemaphoreSubmit Signal(Semaphore *s,const uint64_t v=0,
                                  const VkPipelineStageFlags2 m=VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT)
    {
        return SemaphoreSubmit{s,v,m};
    }

    const bool IsValid()const{return semaphore!=nullptr;}
};

/**
 * 设备队列 wrapper（方案 A §4.1 / R1-1）。
 *
 * 提交状态的所有权已上移到 `SubmissionTracker`：本类不再自持 `submit_count` /
 * fence 环游标，也不再在析构时删除在飞 fence。一次提交必须走
 * 「预留 → vkQueueSubmit → 绑定（或中止）」三段式，预留失败绝不触碰驱动。
 * 生命周期约束：**wrapper 必须先于 `DeviceRuntimeState`（含 tracker）销毁**。
 */
class Queue : public ISubmissionQuerySource
{
    OBJECT_LOGGER

protected:

    const DeviceRuntimeState *dev_attr;
    VkDevice device;
    VkQueue queue;

    SubmissionTracker *tracker;         ///< 提交记录/fence 环/同步域的权威（来自 dev_attr）
    bool ring_registered;               ///< false ⇒ 无 tracker 可用，提交一律拒绝（fail closed）

    uint64_t instance_id;
    uint64_t device_generation;
    bool device_lost;
    bool device_lost_submit_reported;
    /// 关闭期提交拒绝只记一次，避免每帧刷屏。
    bool closure_submit_reported = false;
    void (*submit_handoff_barrier_for_testing_)(void *) = nullptr;
    void *submit_handoff_barrier_user_ = nullptr;

    Fence **fence_list;                 ///< 仅在注册失败时自持（正常路径为 nullptr：环已移交 tracker）
    uint32_t fence_count;

private:

    friend class Device;

    Queue(const DeviceRuntimeState *attr,VkQueue q,Fence **,const uint32_t fc);

public:

    virtual ~Queue();
    Queue(const Queue &) = delete;
    Queue &operator=(const Queue &) = delete;

    operator VkQueue(){return queue;}

    VkResult Present(const VkPresentInfoKHR *pi);

    bool IsDeviceLost() const { return device_lost; }

    /// 提交追踪器（本 wrapper 的环所在）。未注册成功时可能为 nullptr。
    SubmissionTracker * GetSubmissionTracker() const override { return tracker; }

    /// Timestamp valid bits of the queue family backing this wrapper. Zero means the
    /// family cannot be used to read/write timestamps safely.
    uint32 GetTimestampValidBits() const;

    /// 本 wrapper 的提交环是否已注册进 tracker（false ⇒ Submit 一律 fail closed）。
    bool IsRingRegistered() const override { return ring_registered; }

    /**
    * 等待Submit的队列完成操作。这个操作会阻塞当前线程，所以在Submit后请不要立即使用它。而是在下一次队列提交前再做这个操作。
    *
    * **无界**：直接 `vkQueueWaitIdle`。关闭/诊断路径之外的调用方应优先使用
    * `WaitQueueBounded`，否则系统时间/驱动卡死都可能把调用方无限挂住。
    */
    bool WaitQueue();

    /**
    * 有界排空（L3-1c）：以本 wrapper 的提交 token 证据等待「当前已提交工作」完成。
    *
    * - 只覆盖本 wrapper 已入队的提交；同物理队列的其他 wrapper 因提交顺序在前，
    *   被本次等待顺带覆盖（同队列顺序执行）。
    * - 无 tracker/未注册环时退回 `WaitQueue()`（此时没有 token 证据可用）。
    * - 超时或设备丢失返回 false，**不**声称已完成。
    */
    bool WaitQueueBounded(uint64_t time_out_ns);

    /**
    * 等待上一条提交使用的fence信号
    */
    bool WaitLastSubmitFence(const bool wait_all=true,const uint64_t time_out=HGL_NANO_SEC_PER_SEC);

    /// Wait for a specific fence-ring slot if it still owns a submitted operation.
    /// time_out=0 为非阻塞轮询：尚未完成时返回 false，视为正常状态而非失败（不告警）。
    bool WaitFenceAt(uint32_t fence_index,const uint64_t time_out=HGL_NANO_SEC_PER_SEC);

    /// Fence slot that the next successful submission will use.
    uint32_t GetCurrentFenceIndex() const;

    /// Fence slot owned by the most recent successful submission (for per-frame completion evidence).
    uint32_t GetLastSubmittedFenceIndex() const;

    /// 成功提交总数（单调递增；失败提交不计数）。快照完成证明的代次基准。
    uint64_t GetSubmitCount() const;

    /// 「已证明完成」的最高 submit_serial（GPU 静默水位线，R5-a）。与 GetSubmitCount 同一
    /// 序号域，可直接作为回收的 completed_epoch。未注册环 / tracker 关闭 / 设备丢失一律
    /// 返回 0（fail-closed，不声称任何完成事实）。详见
    /// `SubmissionTracker::GetProvenCompletedSerial` 的口径说明。
    uint64_t GetProvenCompletedSerial() const;

    /// Process-unique wrapper identity; valid completion evidence must also match this queue.
    uint64_t GetInstanceId() const override { return instance_id; }

    /// 设备实例代际；与 queue instance 一起构成 token 的身份部分。
    uint64_t GetDeviceGeneration() const override { return device_generation; }

    const DeviceRuntimeState *GetDevAttr() const noexcept { return dev_attr; }

    /// fence 环槽位数。
    uint32_t GetFenceCount() const;

    void SetSubmitHandoffBarrierForTesting(void (*fn)(void *),void *user)
    {
        submit_handoff_barrier_for_testing_ = fn;
        submit_handoff_barrier_user_ = user;
    }

    /// 非阻塞判定「第 submit_serial 次成功提交（占用 fence_index 槽）是否已完成」。
    ///
    /// 证明链（fence 环复用安全）：
    /// - submit_count - submit_serial >= fence_count ⇒ 该提交之后又有 fence_count 次
    ///   成功提交，环已轮转回同一槽位；Submit 在复用前必然等待并确认了旧信号，
    ///   故旧提交一定完成。
    /// - 否则槽位尚未被复用，直接查该 fence 的当前状态。
    /// device_lost / 非法序号 / 非法槽位或序号与槽位不匹配一律返回 false。
    bool IsSubmissionComplete(uint64_t submit_serial,uint32_t fence_index) const;

    /// C4-A：token 版本。身份（queue/device）或序号/槽任一不匹配 ⇒ false。
    bool IsSubmissionComplete(const GpuSubmissionToken &token) const;

    /// C4-A：有限超时等待 token 完成；time_out=0 为非阻塞轮询。
    /// 返回 true 仅表示 token 已被证明完成；device lost / 无效 token 返回 false。
    bool WaitSubmissionComplete(const GpuSubmissionToken &token,
                                uint64_t time_out = HGL_NANO_SEC_PER_SEC);

    /**
    * 检查上一条提交是否已完成（非阻塞）
    */
    bool IsLastSubmitComplete() const;

    /// 提交（等待/信号全部列表化）。
    ///
    /// - 二进制信号量 `value` 必须为 0；timeline 信号量用 `value` 表达时点
    /// - 本队列的 fence 环照常轮转：一次提交占用一格，可用 WaitLastSubmitFence 等它
    /// `out_token` 非空时，仅在本次 `vkQueueSubmit2` 成功后写入有效 token；
    /// 失败/参数非法/device lost 会把 token 重置为无效值。
    ///
    /// R3-B：`bool` 返回值是「本次提交是否成功」的**综合结果**（等价于
    /// `SubmitDetailed(...).IsSubmitted()`），历史语义不变。需要区分
    /// 「驱动调用确定未发生 / 可能已发生但失败 / 不可判定」的调用方改用
    /// `SubmitDetailed`（契约 §4.1）。
    bool Submit(const VkCommandBuffer *cmd_buf,uint32_t cb_count,
                const SemaphoreSubmit *waits,uint32_t wait_count,
                const SemaphoreSubmit *signals,uint32_t signal_count,
                GpuSubmissionToken *out_token = nullptr);

    bool Submit(CommandBuffer *cmd_buf,
                const SemaphoreSubmit *waits,uint32_t wait_count,
                const SemaphoreSubmit *signals,uint32_t signal_count,
                GpuSubmissionToken *out_token = nullptr);

    /**
    * 结构化提交（R3-B，契约 §4.1）。
    *
    * 与 `Submit` 走完全相同的「预留 → 驱动提交 → 绑定/中止」三段式，差别只在返回值：
    *  - 预留失败 / 参数非法 / CB 为空 / device lost 前置拦截 ⇒ `NotSubmitted`
    *    （确定性证据：驱动调用没有发生，上层可以安全取消帧事务）；
    *  - `vkQueueSubmit2` 返回非 `VK_SUCCESS` ⇒ `Failed`（可能已发出，禁止按未提交回滚）；
    *  - 驱动成功但内部绑定失败 ⇒ `Unknown`（保留驱动侧事实，绝不判为未提交）；
    *  - 成功 ⇒ `Submitted` + 与本次调用成对的 `token`。
    * `reason` 恒为静态字面量，`identity` 恒为本队列 `GetInstanceId()`。
    */
    SubmitResult SubmitDetailed(const VkCommandBuffer *cmd_buf,uint32_t cb_count,
                                const SemaphoreSubmit *waits,uint32_t wait_count,
                                const SemaphoreSubmit *signals,uint32_t signal_count);

    SubmitResult SubmitDetailed(CommandBuffer *cmd_buf,
                                const SemaphoreSubmit *waits,uint32_t wait_count,
                                const SemaphoreSubmit *signals,uint32_t signal_count);

    /**
     * 多命令单元一次提交（R3 `rh3-evidence-reserve`）。
     *
     * 全部命令单元共用**同一次**驱动提交与同一个 token：驱动前对每个活跃使用集合
     * 预留、对去重后的每个帧事务只预留一次；任一步失败即全量回滚并在触碰驱动之前
     * 返回 `NotSubmitted`。驱动成功后零分配绑定，失败/不可判定按三态分派。
     */
    SubmitResult SubmitDetailed(CommandBuffer *const *cmd_bufs,uint32_t cb_count,
                                const SemaphoreSubmit *waits,uint32_t wait_count,
                                const SemaphoreSubmit *signals,uint32_t signal_count);
};//class Queue
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
