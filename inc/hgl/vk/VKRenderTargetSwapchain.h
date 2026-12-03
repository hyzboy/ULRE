#pragma once

#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/UploadLaneProvider.h>
#include<hgl/vk/VKSwapchain.h>
#include<hgl/common/RenderOptions.h>
#include<hgl/log/Log.h>
#include<functional>

namespace hgl::graph{


struct CameraInfo;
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

    /// 帧内回读钩子（一次性；见 SetInFrameReadbackHook）
    std::function<void()> in_frame_readback_hook;

    friend class SwapchainModule;

    SwapchainRenderTarget(VulkanDevice* dev,
                          Swapchain* sc,
                          SwapchainFrameSync* slots,
                          uint32_t slot_cnt);

    /// 上传车道来源（由 `SwapchainModule` 注入）：本 RT 不再持有 ECS 世界句柄，
    /// 提交期需要等待的「纹理上传车道」经**下层契约**取一个纯值（无则跳过等待）。
    /// 注入方是纹理管理器（它实现该契约）⇒ 本层不认识任何上层具体类型。
    graph::UploadLaneProvider *upload_lane_provider = nullptr;

public:

    void SetUploadLaneProvider(graph::UploadLaneProvider *provider) { upload_lane_provider = provider; }

    ~SwapchainRenderTarget() override;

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
    /// 钩子内直接调 `graph::ReadbackColorTarget(本 RT, ...)` 即可（引擎回读自身会排空图形队列，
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

    bool                Submit(const SemaphoreSubmit* extra_waits,uint32_t extra_wait_count) override;

    bool                WaitQueue()                          override;
    bool                WaitFence()                          override;

    RenderCmdBuffer*    BeginRender()                        override;
    void                EndRender()                          override;

    uint32_t            GetCurrentFrameIndex()  const       override { return acquired_image; }
    /// per-frame 数据槽总数：主帧槽与离屏槽共用同一段索引空间（见 RenderOptions.h），
    /// ring 类缓冲一律按它分配；本 RT 自己的在途槽数是 slot_count（= image_count）。
    uint32_t            GetFrameCount()         const       override { return HGL_FRAME_SLOT_TOTAL; }

};//class SwapchainRenderTarget

}//namespace hgl::graph
