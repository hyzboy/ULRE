#pragma once

#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/VKFrameSubmission.h>
#include<hgl/vk/UploadLaneProvider.h>
#include<hgl/vk/VKSwapchain.h>
#include<hgl/common/RenderOptions.h>
#include<hgl/log/Log.h>
#include<functional>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk{


/**
 * Per-slot (in-flight frame) synchronization objects.
 * slot_count == swapchain image_count (configurable later).
 * Each slot owns its own imageAvailable / renderFinished semaphores; the queue's fence ring
 * is owned by the device SubmissionTracker (R1-B), not by the queue wrapper.
 */
struct SwapchainFrameSync
{
    Semaphore*   image_available  = nullptr;  ///< vkAcquireNextImageKHR signals this
    Semaphore*   render_finished  = nullptr;  ///< vkQueueSubmit signals, vkQueuePresentKHR waits
    DeviceQueue* queue            = nullptr;  ///< fence ring in tracker; WaitLastSubmitFence = slot is free
};

/**
 * R4-pre-c（§4.6 覆盖增量）：一条 buffer 访问的**建议性租约**（scheduler → 帧主事务）。
 *
 * `key` 用 `SyncResourceRegistry` 的稳定身份（`desc.id` / `desc.generation`），不是
 * `VkBuffer` 指针：指针会随 buffer 重建而失效/复用，身份键才与 `SyncTrace` 的 use 记录
 * 同源于同一份账本。`usage` 由访问意图推出（读写按写计）。
 */
struct SwapchainAdvisoryBufferLease
{
    ResourceIdentity    key;
    ResourceUsage  usage = ResourceUsage::Read;
};

/**
 * Swapchain render target with standard Vulkan WSI synchronization model:
 *
 *   NextFrame()  : wait slot fence -> acquire (signals image_available) -> image ownership check
 *   Submit()     : submit (wait image_available, signal render_finished) -> present (wait render_finished) -> advance slot
 *   WaitFence()  : full drain of all slots (used before resize / recreation)
 *
 * Frame-slot index (current_slot) and acquired swapchain image index (acquired_image) are
 * tracked independently so out-of-order image returns are handled correctly.
 */
class SwapchainRenderTarget : public IRenderTarget
{
    OBJECT_LOGGER

    Swapchain*          swapchain           = nullptr;
    PresentInfo         present_info;

    uint32_t            slot_count          = 0;        ///< Number of in-flight frame slots
    uint32_t            current_slot        = 0;        ///< Which slot is being processed this frame
    uint32_t            acquired_image      = 0;        ///< Image index from vkAcquireNextImageKHR
    bool                fatal_sync_error    = false;    ///< Stop WSI reuse after device loss / failed submit

    SwapchainFrameSync* sync_slots          = nullptr;  ///< [slot_count] - owned
    DeviceQueue**       images_in_flight    = nullptr;  ///< [image_count] - which slot owns each image
    bool                resize_required     = false;
    uint64_t            debug_capture_target = 0;
    uint64_t            debug_capture_frame = 0;
    using FrameNotification = void (*)(IRenderTarget *, uint64_t);
    FrameNotification   frame_submitted = nullptr;
    FrameNotification   frame_submission_failed = nullptr;

    /// 主帧车道（A1）：timeline 信号量，主帧提交 signal、离屏 prepass await 其上一次值。
    /// **延迟创建**：构造期 `ecs_context` 尚未绑定 GPU 设备（`ECSContext::Initialize`
    /// 的入参正是本 RT）⇒ 在构造里建必然拿不到设备、车道恒 null 且不会报错可用。
    Semaphore*          main_lane           = nullptr;
    uint64_t            main_lane_value     = 0;

    /// 幂等取（必要时创建）主帧车道；设备不可用/创建失败 ⇒ 返回 null（调用方按"无车道"降级）
    Semaphore*          EnsureMainLane();

    /// 颜色读回窗口状态：`NextFrame()` 成功后开启，`Submit()` 收尾（Present 之后）关闭。
    /// 只有在这个窗口里，交换链颜色图才是「已 acquire、未 present」⇒ 才可被访问。
    bool                acquire_window_open = false;
    /// acquire 已安排 signal，但尚无成功提交等待它；只允许消费或重建，不能重复 acquire。
    bool                acquire_wait_pending = false;

    /// 帧内回读钩子（一次性；见 SetInFrameReadbackHook）
    std::function<void()> in_frame_readback_hook;

    /* ── R3-D：交换链帧提交事务（§4.4/§4.6）───────────────────────────────
     * 与离屏 `RenderTargetData`（R3-C）同一契约、同一实现模式、**同一套审计计数**
     *（`TxAudit*`，见 VKFrameSubmission.h）。审计必须合并：关闭报告只有设备级的
     * `rt_refs/rt_discards/rt_live` 三个口径，若两条路径各记各的，「离屏归零」会
     * 掩盖「交换链仍有未退休引用」这种缺陷（A7 的正反面）。
     *
     * 槽位 = WSI 在途帧槽（`sync_slots`，== swapchain image_count）：一帧一个事务，
     * 覆盖「acquire → begin → record → submit → present → 复用」整条链。
     * 资源引用 = 本次 acquire 到的那个 image 的 color（`ResourceUsage::Present`）
     * 与 depth（`ResourceUsage::Write`）——**按 image 取键**而非按槽，因为
     * `current_slot` 与 `acquired_image` 独立推进（乱序返回），同一 image 可能被
     * 不同槽先后使用。
     *
     * 关键红线：present 的成败/交换链重建**绝不改写**事务的「已提交」事实（A3）。
     */
    FrameSubmission *txs           = nullptr;
    uint32_t         tx_slot_cap   = 0;   ///< 已分配事务对象数（== slot_count）
    uint32_t         tx_frame_refs = 0;   ///< 本帧 TxOpen 期望/已获取的引用数
    uint64_t         tx_frame_serial = 0; ///< 本 RT 自己的帧序号（非 submission serial）
    uint64_t         tx_owner_id   = 0;   ///< 命令归属 id（换链/重建后换代）
    uint32_t         tx_owner_gen  = 0;   ///< 命令归属代际（提升使旧租约失效）
    /// 本帧从 `FramePassScheduler` 建议性并入的租约数 / 被拒绝数（仅记账，见 MergeAdvisoryLeases）
    uint32_t         tx_merged_leases = 0;
    uint32_t         tx_refused_leases = 0;
    /// R4-pre-c：buffer 覆盖增量单独计数（不与纹理混计，否则审计无法区分两条口径）
    uint32_t         tx_merged_buffers = 0;
    uint32_t         tx_refused_buffers = 0;

    /// 本帧提交的完整结构化结果（`Submit()` 执行期间写入；`SubmitDetailed` 返回它）。
    /// 语义 = **队列提交**这一事实，与 present 成败无关（A3）。
    SubmitResult     last_submit_result;
    /// 最近一次 `vkQueuePresentKHR` 是否成功（与队列提交分开记账）
    bool             last_present_ok = false;

    /// 惰性建立/重建事务槽（换链后 `slot_count` 变化 ⇒ 先销毁再重建，代际 +1）
    bool             TxEnsure();
    /// 槽复用前的收敛（等价 R3-C：已提交⇒同队列证明后退休；未提交⇒请求丢弃）
    bool             TxConvergeForReuse(uint32_t slot);
    /// 用「本槽队列的 last-submit fence 已等待」证明依赖完成并退休引用（false ⇒ 须硬阻塞）
    bool             TxProveSubmitted(uint32_t slot,const char *why);
    /// 按 image 命令自身的 token 收敛，不能用独立推进的 sync slot 事务替代证据。
    bool             TxConvergeUseSet(RenderCmdBuffer *cmd,const char *why);
    /// 全槽排空后顺手退休所有已提交槽（只动 Submitted，未提交的没有丢弃证据）
    void             TxRetireSubmittedSlots(const char *why);
    /// 让「本帧这张 image」上仍持有引用的其它槽先收敛（乱序 acquire 时必然需要）
    void             TxYieldImageHolders();
    /// begin-record 之前开事务并 acquire 本帧 color/depth 引用
    void             TxOpen(uint32_t slot);
    /// 逐引用过退休门并确认释放（返回是否已全部退休）
    bool             TxRetireActiveRefs(FrameSubmission &tx,const char *why);
    /// `vkBeginCommandBuffer` 成功 = 「旧命令已丢弃」的证据
    void             TxConfirmPendingDiscard(uint32_t slot);
    /// `EndRender` 结果：成功 ⇒ MarkRecorded；失败 ⇒ 请求丢弃
    void             TxMarkEnd(bool ended,const char *why);
    /// 设备静默/全槽排空后收敛全部槽（销毁路径的证据落地点）
    void             TxRetireAll(const char *proof);
    void             TxDestroy();
    CommandOwner TxOwner();
    friend class ::hgl::scene::SwapchainModule;

    SwapchainRenderTarget(VulkanDevice* dev,
                          Swapchain* sc,
                          SwapchainFrameSync* slots,
                          uint32_t slot_cnt);

    /// 上传车道来源（由 `SwapchainModule` 注入）：本 RT 不再持有 ECS 世界句柄，
    /// 提交期需要等待的「纹理上传车道」经**下层契约**取一个纯值（无则跳过等待）。
    /// 注入方是纹理管理器（它实现该契约）⇒ 本层不认识任何上层具体类型。
    scene::UploadLaneProvider *upload_lane_provider = nullptr;

public:

    void SetUploadLaneProvider(scene::UploadLaneProvider *provider) { upload_lane_provider = provider; }

    /**
     * 关闭期由**所有者**收敛全部槽与全部 image 命令单元（c06-bare-render-path）。
     *
     * 为什么需要单独一个入口：本类只在帧边界（`NextFrame()` / `WaitFence()`）收敛
     * 「已提交槽 → 引用退休」和「image 命令单元的用途槽 → 收回」。不走进取图/提交/
     * 等待节奏的驱动方式（裸 `world->Render`）永远走不到那里，于是关闭时它们的
     * 用途集仍是 `Submitted + 保活`，退休侧只能报「缓冲没收敛」——归因完全错位。
     *
     * 本方法**不引入平行实现**：事务侧复用 `TxRetireAll`（= 析构路径同一套证明与
     * 丢弃协议），命令单元侧复用 `TxConvergeUseSet`（证明在飞提交）后再由所有者
     * `ConfirmUseReset` 收回用途槽。只做前者不够：可重提交集合即使提交已证明完成
     * 仍会保活用途（`accepting_submits`），退休判定依旧 Pending。
     *
     * 前置条件：调用方必须已证明设备级静默（`IsQuiesceProven()`）。没有该事实时
     * 不得调用——「没等过 fence」不能冒充完成证明。
     *
     * @return true = 每个 image 命令单元都已回到 `Reset`/`DiscardConfirmed`。
     */
    bool ConvergeCommandUsesForClose(const char *why);

    /// RT-3：交换链目标只由 `SwapchainModule` 销毁（与离屏目标同口径）。
    friend class ::hgl::scene::SwapchainModule;

protected:

    ~SwapchainRenderTarget() override;

public:

    /// Acquire the next swapchain image. Handles slot-fence waiting and image ownership tracking.
    bool NextFrame();
    bool NeedsResize() const { return resize_required; }
    Swapchain* GetSwapchain() const { return swapchain; }

    /// 交换链颜色图是否处于「已 acquire、未 present」的窗口（IRenderTarget 覆写）。
    /// 窗口外对交换链颜色图做任何访问（布局转换/拷贝/读回）都是真 VUID。
    bool IsColorReadbackWindowOpen() const override { return acquire_window_open; }
    void RecordCaptureCamera(const CameraInfo *camera);
    uint64_t GetDebugCaptureTargetID() const { return debug_capture_target; }
    uint64_t GetDebugCaptureFrameID() const { return debug_capture_frame; }
    void SetFrameNotifications(FrameNotification submitted, FrameNotification failed)
    {
        frame_submitted = submitted;
        frame_submission_failed = failed;
    }

    /// 帧内回读钩子：在「本帧队列提交之后、vkQueuePresentKHR 之前」执行一次。
    ///
    /// 这是读回交换链颜色图的**唯一合法时点**——此时本帧绘制已提交且 image 仍处于 acquire 态；
    /// 帧外（Tick / Present 之后）读回会触发
    /// `vkQueueSubmit(): ... presentable VkImage ..., but the image has not been acquired`。
    /// 钩子内直接调 `scene::ReadbackColorTarget(本 RT, ...)` 即可（引擎回读自身会排空图形队列，
    /// 故拷贝读到的是本帧已完成的画面）。
    ///
    /// @note 一次性：执行后即清除。需要连续多帧回读就每帧重设。
    /// @note 只在提交成功后才执行；提交失败的帧会把钩子留到下一次成功窗口。
    void SetInFrameReadbackHook(std::function<void()> fn) { in_frame_readback_hook = std::move(fn); }

    // --- IRenderTarget interface ---
    Framebuffer*        GetFramebuffer()                    override;
    RenderPass*         GetRenderPass()                     override;
    uint32_t            GetColorCount()                     override;
    bool                hasDepth()                          override;
    bool                IsSwapchain()                 const  override { return true; }
    Texture2D*          GetColorTexture(int index = 0)      override;
    Texture2D*          GetDepthTexture()                   override;

    DeviceQueue*        GetQueue()                          override;
    RenderCmdBuffer*    GetRenderCmdBuffer()                 override;

    /// 主帧车道（A1）：主帧提交 signal，离屏 prepass await 上一次主帧的值
    Semaphore*          GetMainLane()                        override { return EnsureMainLane(); }
    uint64_t            GetMainLaneValue()             const override { return main_lane_value; }

    /**
     * R3-D：主帧车道值**预览**（与 `RenderTargetData::PeekLaneSignalValue` 同规则）。
     * 提交前就消耗值的话，一次被硬阻塞/确定未提交的主帧会留下**永远不会 signal 的等待值**，
     * 而离屏 prepass 正是通过 `AddFrameLaneWait(GetMainLane(), GetMainLaneValue())` 等它
     * ⇒ 整帧卡死。故 signal 值先预览，只在 `vkQueueSubmit2` 成功后 Commit（见 Submit）。
     * 定义在 .cpp（需要 `Semaphore` 完整类型）。
     */
    uint64_t            PeekMainLaneSignalValue();
    void                CommitMainLaneSignalValue(uint64_t value);

    /**
     * R3-D（§4.6）：把 `FramePassScheduler` 本帧声明的 pass 租约**建议性**并入主事务。
     *
     * 为什么是「建议性」而不是硬阻塞（与 owner 决策②区分开）：
     * - 这些资源（阴影图/HZB/gbuffer 等）已由**各自离屏 RT 的事务**（R3-C）持有权威引用，
     *   生命周期保护已经成立；交换链事务再记一份只是把「本帧确实读过它们」写进同一份账本，
     *   便于审计与后续跨队列证据。
     * - 若把拒绝当成硬阻塞，就会让「主事务引用上限」这种**记账容量**问题直接掐断出帧，
     *   而真正该硬阻塞的是 `PrepareSubmit` 耗尽（决策②）。两者口径不同。
     * 因此：容量不足 / 独占冲突 / 状态不符 ⇒ 计数 + 汇总日志，**不**影响出帧。
     *
     * 本帧交换链自身的 color/depth（`TxOpen` 以 Present/Write 独占取得）在枚举时被排除：
     * 它们本来就是本事务的权威引用，再请求 Read 只会得到 `exclusive-usage-held`
     *（`SetupScheduledTarget` 的 bind_color/bind_depth 必定登记它们）⇒ 不排除就会让
     * 「被拒才出声」退化为每 pass 每帧一条。排除后正常帧静默。
     *
     * @return 新并入的事务引用数（`Already` 复用不计入 refs 审计，但计入返回值为「已覆盖」）
     */
    int                 MergeAdvisoryLeases(Texture2D *const *textures,int count);
    /// 本帧建议性租约：并入数 / 被拒数（供关闭报告与 R3-F 台账消费）
    uint32_t            GetMergedAdvisoryLeases() const { return tx_merged_leases; }
    uint32_t            GetRefusedAdvisoryLeases() const { return tx_refused_leases; }

    /**
     * R4-pre-c（§4.6 覆盖增量）：把本帧声明/影子的 **buffer 访问**并入主事务。
     *
     * 与 `MergeAdvisoryLeases` 同口径（建议性、只记账、拒绝不影响出帧），但键来自
     * `SyncResourceRegistry` 身份，因此覆盖判定不再依赖「调用方恰好把 buffer 当成了附件」。
     *
     * 与纹理版的两点刻意差异：
     * - 键取自 `SyncResourceRegistry` 身份（`generation>=1`），而附件键的 `generation`
     *   恒为 0 ⇒ 两套键天然不相交，buffer 引用不可能冒充某个附件（不满足的项直接丢弃）。
     * - 预留 `kAdvisoryBufferRefHeadroom` 个引用槽给交换链自己的附件与 Present 引用：
     *   buffer 数量可以远大于纹理，不能让它把主车道挤到 `PrepareSubmit` 耗尽（owner 决策②
     *   里那才是该硬阻塞的事）。超出预留的部分只计数，出帧不受影响。
     * - 已被本事务**独占**持有的键直接跳过（`FrameSubmission::QueryReferenceUsage`）：同一帧内
     *   本函数会被多次调用，而声明表是整帧累积的，写意图的 buffer 会被重复请求并必然判
     *   `exclusive-usage-requested`。跳过 = 已覆盖，既不丢覆盖也不会把正常帧计入 refused。
     *
     * 计数口径与纹理版一致：`FrameDiag::Ok()` 含 `Already`（同键复用算已覆盖，但不进
     * 引用审计），只有 `Rejected`/`Blocked` 记为被拒。
     *
     * @return 已覆盖的事务引用数（含同键复用）
     */
    int                 MergeAdvisoryBufferLeases(const SwapchainAdvisoryBufferLease *leases,
                                                  int count);
    /// R4-pre-c：buffer 覆盖增量：并入数 / 被拒数
    uint32_t            GetMergedAdvisoryBuffers() const { return tx_merged_buffers; }
    uint32_t            GetRefusedAdvisoryBuffers() const { return tx_refused_buffers; }

    bool                Submit(const SemaphoreSubmit* extra_waits,uint32_t extra_wait_count) override;

    /**
     * R3-D：结构化提交入口（契约 §4.1）。
     *
     * 本实现**不新走一条提交路径**：直接复用 `Submit()`（唯一一次驱动调用的地方），
     * 返回它在本次调用期间写入的 `last_submit_result`。差别在于 `Submit()` 从 R3-D 起
     * 用 `DeviceQueue::SubmitDetailed` 取真实分类结果，并在其前后推进帧事务：
     *  - 事务预留被拒 ⇒ **不调用** `vkQueueSubmit*`，返回 `NotSubmitted`（A1 硬阻塞）；
     *  - 提交成功 ⇒ `CommitSubmitted`（既成事实，present 成败不再改写，A3）；
     *  - 确定未提交 ⇒ `CancelReservation`（不当 fatal，本帧可整体作废重试）；
     *  - `Failed`/`Unknown` ⇒ `MarkSubmitUnknown`（可能已发出 ⇒ 冻结）。
     * 因此本函数是「同一份证据的另一种返回形态」，不是事后重新组装（§4.2 禁双采样）。
     */
    SubmitResult        SubmitDetailed(const SemaphoreSubmit* extra_waits,uint32_t extra_wait_count) override;

    /// 最近一次提交的结构化结果（队列提交事实；present 见 LastPresentOk）
    const SubmitResult& LastSubmitResult() const { return last_submit_result; }
    /// 最近一次 present 是否成功（与队列提交分离，A3）
    bool                LastPresentOk() const override { return last_present_ok; }

    /// 槽 `current_slot` 正在使用的事务（未建立时 nullptr）。只读用途：审计/调试桥。
    FrameSubmission*    GetTx() { return (txs && current_slot<tx_slot_cap)? &txs[current_slot] : nullptr; }

    bool                WaitQueue()                          override;
    bool                WaitFence()                          override;

    RenderCmdBuffer*    BeginRender()                        override;
    void                EndRender()                          override;

    uint32_t            GetCurrentFrameIndex()  const       override { return acquired_image; }
    /// per-frame 数据槽总数：主帧槽与离屏槽共用同一段索引空间（见 RenderOptions.h），
    /// ring 类缓冲一律按它分配；本 RT 自己的在途槽数是 slot_count（= image_count）。
    uint32_t            GetFrameCount()         const       override { return HGL_FRAME_SLOT_TOTAL; }

};//class SwapchainRenderTarget

}//namespace hgl::vk

#include<hgl/vk/VkCompat.h>
