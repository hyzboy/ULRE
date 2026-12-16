#pragma once

#include<hgl/vk/VK.h>
#include<hgl/vk/VKSemaphore.h>
#include<hgl/vk/Queue.h>
#include<hgl/vk/VKFrameSubmission.h>
#include<hgl/vk/VKSubmitResult.h>
#include<hgl/common/RenderOptions.h>
#include<hgl/sync/Atomic.h>
#include<hgl/log/Log.h>
#include<hgl/vk/VkContractAliases.h>

namespace hgl::vk{

/**
 * 离屏渲染目标的设备侧资源集合。
 *
 * ## in-flight 帧槽（A7）
 *
 * `slot_count` 组 {cmd_buf, queue(1 fence), render_complete_semaphore} 按提交次数轮转：
 * 一次提交占用一格，复用某格前等它自己的 fence（标准 WSI 模型，见
 * SwapchainRenderTarget 的 sync_slots）。slot_count==1 时行为与改造前一致
 * （每次提交前都等上一次提交完成，零重叠）。
 *
 * ## per-frame 数据槽
 *
 * 本 RT 的每帧 CPU 数据（L2W ring / CameraInfo 行 / Viewport / 阴影 UBO）写在数据槽
 * `[data_slot_base, data_slot_base+slot_count)`，与交换链主帧槽 `[0, HGL_FRAME_SLOT_MAIN)`
 * **不相交**（见 RenderOptions.h 的槽划分）。这是 A1/A7 的关键：改造前离屏 RT 的
 * `GetCurrentFrameIndex()` 恒为 0，prepass 的每帧写会落在在途主帧的槽 0 上，只能靠
 * RenderTo 开头的全槽排空兜住（RenderSystemCore::BeginFrame 的 T10 注释）。
 */
struct RenderTargetData
{
    OBJECT_LOGGER

    /// 附件集合：Shared 时 attachment_frame_count==1；PerFrame 时每个在途提交槽一组。
    bool                per_frame_attachments  = false;
    uint32_t            attachment_frame_count = 1;
    Framebuffer **      fbos                   = nullptr;  ///<[attachment_frame_count]
    Device *      device         = nullptr;   ///<所属设备；销毁同步对象前必须 WaitIdle
                                                   ///<（lane 有**外部**等待者：主帧提交 await 它，
                                                   ///< 见 Context.cpp 的 AddFrameLaneWait）

    uint32_t            color_count    = 0;         ///<每个附件集合的颜色成分数量
    Texture2D **        color_textures = nullptr;   ///<[attachment_frame_count * color_count]（帧优先排列）
    Texture2D **        depth_textures = nullptr;   ///<[attachment_frame_count]，空项表示无深度

    // ---- in-flight 帧槽 ----

    uint32_t            slot_count     = 0;         ///<帧槽数（>=1）
    uint32_t            slot_index     = 0;         ///<当前槽游标（每次提交前进一格）

    RenderCmdBuffer **  cmd_bufs                   = nullptr;   ///<[slot_count]
    Queue **      queues                     = nullptr;   ///<[slot_count]，各持 1 fence

    // ---- 车道（A1：双向跨帧排序）----

    /// timeline 信号量：本 RT 的车道。离屏提交在它上面 signal（每次提交前进一个值），
    /// 主帧提交 await 本帧提交过的值 ⇒ GPU 侧保证「主帧采样阴影前，prepass 已写完」。
    Semaphore *         lane                       = nullptr;
    uint64_t            lane_value                 = 0;         ///<最近一次已提交的信号值（0=未提交）

    // ---- per-frame 数据槽空间 ----

    uint32_t            data_slot_base   = 0;                       ///<本 RT 数据槽带起点
    uint32_t            frame_slot_total = HGL_FRAME_SLOT_TOTAL;    ///<全局数据槽总数

    // ---- R3-C：帧提交事务（契约 §4.2/§4.5/§4.6；覆盖 A4/A5/A6/A7 离屏侧）----

    /**
     * 每个 in-flight 槽一个事务，而不是每个 RT 一个。
     *
     * 理由（A7）：slot_count>1 时两帧可同时在途，槽 k 的附件引用只能由
     * **槽 k 自己的 fence** 证明完成；共用一个事务会让「等旧槽 fence」被误当成
     * 「新槽引用已退休」（§4.5 明确禁止用最近提交冒名顶替）。
     */
    FrameSubmission *   txs             = nullptr;  ///<[tx_slot_cap]，首帧惰性分配；Clear() 释放
    uint32_t            tx_slot_cap     = 0;        ///<已分配事务数（== 分配时 slot_count）
    uint32_t            tx_frame_refs   = 0;        ///<本帧 BeginRender 声明的附件数（0=真空帧）
    uint64_t            tx_frame_serial = 0;        ///<本 RT 事务序号（单调递增，跨代际不复用）
    uint64_t            tx_owner_id     = 0;        ///<命令所有者 id（进程内唯一，首次取号）
    uint32_t            tx_owner_gen    = 0;        ///<命令所有者代际（每次重建 +1，旧租约判 stale）

    void              (*submit_handoff_barrier_for_testing_)(void *) = nullptr;
    void *              submit_handoff_barrier_user_ = nullptr;

public:

    void SetSubmitHandoffBarrierForTesting(void (*fn)(void *),void *user) noexcept
    {
        submit_handoff_barrier_for_testing_ = fn;
        submit_handoff_barrier_user_ = user;
    }

    uint32_t GetSlotCount() const { return slot_count; }
    uint32_t GetSlotIndex() const { return slot_index; }

    /// 本帧使用的 per-frame 数据槽号（L2W ring / CameraInfo 行 / Viewport 槽按它取号）
    uint32_t GetCurrentFrameIndex() const { return data_slot_base + slot_index; }

    /// per-frame 数据槽总数（全局：主帧槽 + 离屏槽共用一段索引空间）
    uint32_t GetFrameCount() const { return frame_slot_total; }

    RenderCmdBuffer *GetCmdBuffer() const { return cmd_bufs ? cmd_bufs[slot_index] : nullptr; }
    Queue *    GetQueue()     const { return queues   ? queues[slot_index]   : nullptr; }

    /// 本 RT 的车道（timeline）（A1 双向排序：离屏 signal / 主帧 await）
    Semaphore *      GetLane()      const { return lane; }
    uint64_t         GetLaneValue() const { return lane_value; }

    /**
     * R3-D：预览本帧将 signal 的车道值，**不推进**任何状态。
     *
     * 为什么不能「提交前先消耗掉一个值」：`WorldRenderRunner` 用 `GetLaneValue()`
     * 把「最近一次**成功提交**的车道值」挂到主帧等待列表上。旧的 `NextValue()` 会在提交前
     * 就推进游标，一次被硬阻塞/确定性未提交的调用会留下一个**永远不会被 signal 的等待值**
     * ⇒ 主帧提交永久 pending（比崩溃更难查）。`Semaphore` 已删除该取号器，只保留不写状态的
     * `PeekNextValue()` 与提交成功后才调用的 `CommitSignalValue()`。
     * 与 `Semaphore::PeekNextValue()` 等价：返回值 = 当前值 + 1。
     */
    uint64_t PeekLaneSignalValue() const { return lane ? lane->PeekNextValue() : 0; }

    /// R3-D：仅在 `queue submit` 成功后落地（见 SubmitDetailed）。
    void CommitLaneSignalValue(const uint64_t value)
    {
        if(lane)
            lane->CommitSignalValue(value);
        lane_value = value;
    }

    /// 提交（等待列表由调用方给出：上传完成、主帧车道等）。
    /// `out_token` 非空时仅在 queue submit 成功后写入有效凭据。
    /// R3-C 起本函数是 `SubmitDetailed` 的 bool 适配层（true == 已提交）。
    bool Submit(const SemaphoreSubmit *extra_waits,uint32_t extra_wait_count,
                GpuSubmissionToken *out_token = nullptr);

    /**
     * R3-C：结构化提交（契约 §4.1）。
     *
     * 顺序固定：`PrepareSubmit` 预留 ⇒ 真实 `vkQueueSubmit` ⇒ 按结果推进事务。
     * 预留被拒（容量/状态/冻结）时**不调用** `vkQueueSubmit*`，直接返回
     * `NotSubmitted`（A1：硬阻塞，不放行）。提交结果分类：
     *  - `Submitted`    ⇒ `CommitSubmitted`（既成事实，之后 present/替换/resize 不可回退）
     *  - `NotSubmitted` ⇒ `CancelReservation`（确定性证据：驱动调用未发生）
     *  - `Failed`/`Unknown` ⇒ `MarkSubmitUnknown`（可能已发出 ⇒ 冻结，绝不回滚成「未提交」）
     */
    SubmitResult SubmitDetailed(const SemaphoreSubmit *extra_waits,uint32_t extra_wait_count,
                                GpuSubmissionToken *out_token = nullptr);

    /// 当前槽正在使用的事务（未建立时 nullptr）。只读用途：审计与调试桥。
    FrameSubmission * GetTx() const { return (txs && slot_index<tx_slot_cap)? &txs[slot_index] : nullptr; }

    /// 关闭审计：所有存活离屏事务当前仍持有的资源引用数（期望收敛到 0）。
    static int64_t GetAuditResourceRefs();
    /// 关闭审计：仍等待「命令已丢弃」确认的离屏事务数。
    static int64_t GetAuditPendingDiscards();
    /// 关闭审计：存活事务对象数（== 在用的 RT 槽位总数）。
    static int64_t GetAuditLiveTransactions();

    /// 当前提交槽对应的附件集合下标；共享附件恒为 0。
    uint32_t GetAttachmentFrameIndex() const
    {
        if(!per_frame_attachments || attachment_frame_count==0u)
            return 0u;

        return slot_index % attachment_frame_count;
    }

    Texture2D *GetColorTextureAt(const uint32_t frame,const uint32_t index)
    {
        if(index>=color_count || !color_textures || frame>=attachment_frame_count)
            return(nullptr);

        return color_textures[size_t(frame)*color_count+index];
    }

    Texture2D *GetDepthTextureAt(const uint32_t frame)
    {
        if(!depth_textures || frame>=attachment_frame_count)
            return(nullptr);

        return depth_textures[frame];
    }

    Framebuffer *GetFramebufferAt(const uint32_t frame)
    {
        if(!fbos || frame>=attachment_frame_count)
            return(nullptr);

        return fbos[frame];
    }

    Texture2D *GetColorTexture(const uint32_t index)
    {
        return GetColorTextureAt(GetAttachmentFrameIndex(),index);
    }

    Texture2D *GetDepthTexture()
    {
        return GetDepthTextureAt(GetAttachmentFrameIndex());
    }

    Framebuffer *GetFramebuffer()
    {
        return GetFramebufferAt(GetAttachmentFrameIndex());
    }

    RenderCmdBuffer *BeginRender();

    bool EndRender();
    virtual void Clear();

protected: // R3-C 事务推进（只在 BeginRender/EndRender/Submit*/Clear 内调用）

    CommandOwner TxOwner();

    /// 按当前 slot_count 建立事务数组（幂等；失败返回 false）
    bool TxEnsure();
    /// 槽复用前的收敛：已提交⇒按 fence 证明退休引用；未提交⇒请求丢弃（确认延到 CB 重置后）。
    /// 事务被冻结或引用无法证明退休 ⇒ false（硬阻塞本槽，不得继续录制）。
    bool TxConvergeForReuse(uint32_t slot);
    /// 为新帧打开事务并登记附件引用（每个附件一次 Write 租约；拒绝时不阻塞录制，只记账）
    void TxOpen(uint32_t slot);
    /// 把 `tx` 中所有仍活跃的引用走完 BeginRetire→ConfirmPayloadReleased；无法证明 ⇒ false
    bool TxRetireActiveRefs(FrameSubmission &tx,const char *why);
    /// R6：把同一份完成证明回报给该槽命令单元的用途集合（事务引用与用途是两套账）。
    /// 不回报则下一轮 Begin() 的 ConfirmReset 会因「在飞未证明」被拒：旧用途永久保活、
    /// 新一轮用途录制被 not-recording 拒绝。回报被拒 ⇒ false（硬阻塞，不伪造完成）。
    bool TxConvergeUseSet(uint32_t slot,uint64_t qid,
                          const hgl::ValueArray<DependencySnapshot> &deps,const char *why);
    /// `vkBeginCommandBuffer` 成功后确认丢弃（命令缓冲被重置 = 「命令已丢弃」证据）
    void TxConfirmPendingDiscard(uint32_t slot);
    /// `EndRender` 结果记账：成功⇒MarkRecorded；失败⇒RequestDiscard（等待重置证据）
    void TxMarkEnd(bool ended,const char *why);
    /// 设备静默后收敛全部事务（Clear 用），并把残余引用计入审计
    void TxRetireAll(const char *proof);
    /// 释放事务数组（Close 由各事务析构完成）
    void TxDestroy();

};//struct RenderTargetData

}//namespace hgl::vk

#include<hgl/vk/VkFwd.h>
