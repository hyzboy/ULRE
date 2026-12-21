#include <hgl/ecs/systems/render/frame/RenderSystemCore.h>
#include <hgl/ecs/render/vulkan/Context.h>
#if ULRE_ENABLE_DEBUG_VIEW
#include <hgl/ecs/support/debug/DebugViewPass.h>
#endif
#include <hgl/scene/render/RenderContext.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/log/Log.h>



namespace hgl::ecs {

RenderSystemCore::RenderSystemCore(ECSContext* ctx)
    : world(ctx), gpu_device(nullptr), render_target(nullptr),
    swapchain_image_index(0), frame_begun(false), render_pass_begun(false) {
    if (!world) {
        LogErrorF("RenderSystemCore: ECSContext is null");
    }
}

RenderSystemCore::~RenderSystemCore() {
    if (gpu_device) {
        // R3-H 收口：与其它拆卸路径同构，把这次「未经 tracker 的设备级等待」
        // 纳入 RunRawQueueOp 的 QueueSyncGuard 与 untracked_ops 记账（R3-C 口径），
        // 失败时留下带可审计原因的错误行，而不是吞掉 VkResult。
        // 语义不变：仍是析构时的阻塞静默等待；device 已丢失时 vkDeviceWaitIdle
        // 快速返回 VK_ERROR_DEVICE_LOST（WaitIdleResult 已落设备级丢失位）。
        auto *tracker = gpu_device->GetSubmissionTracker();
        const VkResult idle = hgl::render::vulkan::RunRawQueueOp(tracker,
            gpu_device->GetGraphicsQueue(),
            [this]() { return gpu_device->WaitIdleResult(); });
        if (idle != VK_SUCCESS)
            LogWarningF("RenderSystemCore: ~RenderSystemCore WaitIdle 未成功 result={}（设备可能已丢失或已终结）",
                       static_cast<int>(idle));
    }
}

bool RenderSystemCore::Initialize() {
    if (!world) {
        LogErrorF("RenderSystemCore::Initialize: ECSContext is null");
        return false;
    }

    gpu_device = world->Environment().GetGPUDevice();
    render_target = world->Environment().GetRenderTarget();

    if (!gpu_device || !render_target) {
        LogErrorF("RenderSystemCore::Initialize: gpu_device or render_target is null");
        return false;
    }

    LogInfoF("RenderSystemCore initialized successfully");
    return true;
}

bool RenderSystemCore::BeginFrame() {
    // 每次BeginFrame时重新获取render_target，因为窗口resize时可能被重建
    if (world) {
        render_target = world->Environment().GetRenderTarget();
    }

    if (!render_target) {
        LogErrorF("RenderSystemCore::BeginFrame: render_target is null");
        return false;
    }

    if (frame_begun) {
        LogWarningF("RenderSystemCore::BeginFrame: frame already begun");
        return false;
    }

    render_cmd = render_target->BeginRender();
    if (!render_cmd)
    {
        LogErrorF("RenderSystemCore::BeginFrame: BeginRender failed");
        return false;
    }

    // 命令缓冲的帧内权威在 ECSContext::Runner().SetCurrentRenderCmd（BeginManagedRenderFrame
    // 也会调它）——RenderContext::current_render_cmd_buf 副本已删除
    if (world)
    {
        world->Runner().SetRenderSubmissionSerial(render_submission_serial);
    }

    // T10 隐含不变量：本 index 驱动 L2W 等 per-frame ring 的槽位选择。
    // 离屏 RenderTo（如 shadow prepass）发生主帧 acquire 之前，render_target
    // 切到离屏 RT 后此处返回 0 → prepass 的 ring 写全部落在槽 0。当前正确性
    // 依赖 RenderTo 开头的全槽排空（WaitFence all slots，见 Context.cpp 的
    // BeginManagedRenderFrame(false) 路径）——若为性能改为只等当前槽，离屏
    // 写会踩坏在途帧的 ring 槽 0，表现为偶发的顶点/矩阵错乱。
    swapchain_image_index = render_target->GetSwapchainImageIndex();

    frame_begun = true;
    render_pass_begun = false;
    scheduled_pass_completed = false;
    return true;
}

bool RenderSystemCore::BeginRenderPass(const hgl::render::vulkan::RenderPassOptions *options)
{
    if (!frame_begun || !render_cmd)
    {
        LogWarningF("RenderSystemCore::BeginRenderPass: frame not ready");
        return false;
    }

    // clear 值必须在 vkCmdBeginRendering 之前写入——BeginRendering 构造
    // VkRenderingAttachmentInfo 时即拷贝 clear_values，之后再设置只对下一帧
    // 生效（RenderOnce 类一次性渲染会拿到未初始化的黑色清屏值）
    //
    // depth-only RT（shadow map）没有颜色附件：此时 clear_values[0] 是深度槽
    // （VkClearValue 的 color 与 depthStencil 是同一 union），写颜色会覆盖
    // 深度清屏值。深度的清屏值由 BeginRendering 内部置为 1.0f。
    //
    // 清屏色唯一权威在 RT 上（RenderTargetDesc::clear_color / SetClearColor）
    if (render_target && render_target->GetColorCount() > 0)
        render_cmd->SetClearColor(0, render_target->GetClearColor());

    if(!render_cmd->BeginRendering(render_target, options))
        return false;
    render_pass_begun = true;
    scheduled_pass_completed = false;
    capture_pass_safe = !options || (!options->load_color && !options->load_depth
                                     && !options->use_scissor && !options->clear_scissor_depth
                                     && !options->clear_scissor_color);
    capture_clear_depth = options ? options->clear_depth_value : 0.0f;
    return true;
}

bool RenderSystemCore::EndRenderPass()
{
    if (!frame_begun || !render_pass_begun || !render_cmd)
        return false;

    render_cmd->EndRendering();
    render_pass_begun = false;
    return true;
}

bool RenderSystemCore::CompleteScheduledRenderPass(const hgl::render::vulkan::RenderPassOptions *options)
{
    if(!frame_begun || render_pass_begun || !render_cmd)
        return false;

    scheduled_pass_completed = true;
    capture_pass_safe = !options || (!options->load_color && !options->load_depth
                                     && !options->use_scissor && !options->clear_scissor_depth
                                     && !options->clear_scissor_color);
    capture_clear_depth = options ? options->clear_depth_value : 0.0f;
    return true;
}

bool RenderSystemCore::EndFrame() {
    if (!frame_begun) {
        LogWarningF("RenderSystemCore::EndFrame: frame not begun");
        return false;
    }

    // 重新获取render_target以防resize时被重建
    if (world) {
        render_target = world->Environment().GetRenderTarget();
    }

    if (!render_target) {
        LogErrorF("RenderSystemCore::EndFrame: render_target is null");
        frame_begun = false;
        render_pass_begun = false;
        scheduled_pass_completed = false;
        return false;
    }

    const bool pass_completed = render_pass_begun || scheduled_pass_completed;
    if (render_cmd && render_pass_begun)
    {
        render_cmd->EndRenderingPresent(render_target);   // Dynamic Rendering（EndRendering + color→PRESENT_SRC 布局转换）
        render_target->MarkManagedCapturePass(capture_pass_safe,capture_clear_depth);
    }
    else if(render_cmd && scheduled_pass_completed)
    {
        render_target->MarkManagedCapturePass(capture_pass_safe,capture_clear_depth);
    }

#if ULRE_ENABLE_DEBUG_VIEW
    if(render_cmd && pass_completed && render_target->IsSwapchain())
        DebugViewPass::Record(world,render_cmd,render_target);
#endif

    render_target->EndRender();
    const bool valid=pass_completed && render_target->IsRenderRecordingValid();

    // 帧计数（见 WorldRenderRunner.h 的口径说明）：仅用于帧分段/诊断，非提交凭据（R3-G）。
    ++render_submission_serial;
    render_cmd = nullptr;
    frame_begun = false;
    render_pass_begun = false;
    scheduled_pass_completed = false;
    capture_pass_safe = false;
    return valid;
}

} // namespace hgl::ecs
