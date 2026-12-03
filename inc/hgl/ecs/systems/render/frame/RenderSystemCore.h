#pragma once

#include<hgl/ecs/core/system/System.h>
#include<hgl/log/log.h>
#include<hgl/color/Color4f.h>
#include <memory>
#include <vector>
#include <vulkan/vulkan.h>

namespace hgl {
    namespace graph {
        class IRenderTarget;
        class VulkanDevice;
        class RenderCmdBuffer;
        struct RenderPassOptions;
    }
}

namespace hgl::ecs {

class ECSContext;

/**
 * 渲染系统核心 - 替代旧的集中式入口
 *
 * 职责：
 * - 管理 Vulkan 设备和队列
 * - 协调所有渲染系统的执行
 * - 管理 Swapchain 和帧同步（Fence、Semaphore）
 * - 处理命令缓冲区的创建、记录和提交
 *
 * 使用流程示例：
 * @code
 *   auto world = std::make_shared<ECSContext>("main_world");
 *   world->Initialize(gpu_device, render_target);
 *
 *   auto core = std::make_unique<RenderSystemCore>(world.get());
 *   core->Initialize();
 *
 *   // 主循环
 *   while (running) {
 *       if (!core->BeginFrame()) continue;     // 获取 swapchain 图像
 *       world->Tick(dt);                        // 更新逻辑
 *       world->Render(core->GetRenderCmd(), dt); // 执行渲染命令
 *       core->EndFrame();                       // 提交命令并 Present
 *   }
 * @endcode
 */
class RenderSystemCore
{
    OBJECT_LOGGER

private:
    ECSContext* world;
    hgl::graph::VulkanDevice* gpu_device;
    hgl::graph::IRenderTarget* render_target;

    // 帧同步由渲染目标自身持有（SwapchainRenderTarget 的 sync_slots /
    // 离屏 RT 的队列 fence），本类不重复管理同步原语

    // 帧计数（EndFrame 记录尾 ++，先于本帧实际提交）：**非 GPU 完成凭据**，
    // 禁止用于退休/回收基准（R3-G；凭据时钟见 GetGraphicsSubmitSerial）。
    uint64_t render_submission_serial = 0;
    uint32_t swapchain_image_index = 0;
    bool frame_begun = false;
    bool render_pass_begun = false;
    bool scheduled_pass_completed = false;
    bool capture_pass_safe = false;
    float capture_clear_depth = 0.0f;

    // 渲染命令缓冲区
    hgl::graph::RenderCmdBuffer* render_cmd = nullptr;

public:
    /**
     * 构造函数
     * @param ctx ECS 世界上下文
     */
    explicit RenderSystemCore(ECSContext* ctx);

    ~RenderSystemCore();

    /**
     * 初始化渲染系统核心
     *
     * 可选操作（RenderSystemCore 会自动从 ECSContext 获取）：
     * - GPU 设备
     * - 渲染目标
     * - 创建同步原语
     *
     * @return 成功返回 true，失败返回 false
     */
    bool Initialize();

    /**
     * 开始一帧的渲染
     *
     * 流程：
     * 1. 等待上一帧的 Fence 完成
     * 2. 获取 Swapchain 中下一个可用图像
     * 3. 重置 Fence
     * 4. 分配并开始记录命令缓冲区
     *
     * @return 成功返回 true
     *         失败返回 false（如 Swapchain 过期，需要重新创建）
     *
     * 示例：
     * @code
     *   if (!core->BeginFrame()) {
     *       // Swapchain 过期，重创建后重试
     *       core->Initialize();
     *       continue;
     *   }
     * @endcode
     */
    bool BeginFrame();

    /**
     * Begin render pass on current frame command buffer.
     * Must be called after BeginFrame() and before issuing draw commands.
     */
    bool BeginRenderPass(const hgl::graph::RenderPassOptions *options = nullptr);

    /// End an intermediate Dynamic Rendering pass without presenting.
    /// The caller may begin another pass on the same frame command buffer.
    bool EndRenderPass();

    /// 标记由 FramePassScheduler 录制并结束的帧末 Graphics Pass。
    bool CompleteScheduledRenderPass(const hgl::graph::RenderPassOptions *options = nullptr);

    /**
     * 结束一帧的渲染
     *
     * 流程：
     * 1. 停止记录命令缓冲区
     * 2. 提交命令缓冲区到 Graphics Queue
     * 3. 提交 Present 命令到 Present Queue
     * 4. 提交信号量用于下一帧同步
     *
     * 调用此方法后，render_cmd 变为无效
     */
    bool EndFrame();

    /**
     * 获取当前渲染命令缓冲区
     *
     * 仅在 BeginFrame() 和 EndFrame() 之间有效
     *
     * @return 命令缓冲区指针
     *         如果未在 BeginFrame/EndFrame 间调用，返回 nullptr
     *
     * 示例：
     * @code
     *   auto cmd = core->GetRenderCmd();
     *   if (cmd) {
     *       world->Render(cmd, dt);
     *   }
     * @endcode
     */
    hgl::graph::RenderCmdBuffer* GetRenderCmd() {
        return frame_begun ? render_cmd : nullptr;
    }

    /// clear 值不再由本类缓存：BeginRenderPass 直接读当前 render_target 上的
    /// 权威清屏色（IRenderTarget::GetClearColor，由 RenderTargetDesc 声明）

    /**
     * 获取当前的 Swapchain 图像索引
     *
     * 仅在 BeginFrame() 之后有效
     */
    uint32_t GetSwapchainImageIndex() const { return swapchain_image_index; }
};

} // namespace hgl::ecs
