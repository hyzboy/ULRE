#pragma once

#include <hgl/platform/Window.h>
#include <hgl/render/vulkan/Instance.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/type/String.h>
#include <hgl/math/Vector.h>
#include <hgl/scene/module/SwapchainModule.h>
#include <memory>
#include <hgl/render/vulkan/VkFwd.h>
#include<hgl/app/AppIncludes.h>

namespace hgl::scene
{
    class GraphicsContext;
    class SwapchainModule;
    class RenderContext;
}

namespace hgl::ecs
{
    class ECSContext;
}

namespace hgl::app
{

    /**
     * Init() 失败分类：调用方测试仅可把明确的运行环境缺失记为跳过，
     * 其它初始化失败（shader 编译器、GraphicsContext、ECSContext 等）必须按失败处理。
     */
    enum class AppInitFailure
    {
        None = 0,
        EnvironmentUnavailable, ///< 无图形窗口会话、无 Vulkan 运行库或无兼容设备
        InitializationFailed,   ///< 环境存在但初始化内部失败（不得当作跳过）
    };

    /**
     * AppFramework - Application lifecycle management
     *
     * Responsibilities:
     * - Window creation and management
     * - Vulkan instance and device initialization
     * - Event dispatching
     * - Application lifecycle (Init, Tick, Resize, Close)
     *
     * Does NOT:
     * - Implement graphics context interface (use VulkanGraphicsContext)
     * - Directly manage graphics resources (delegated to VulkanGraphicsContext)
     *
     * Usage with WorkManager:
     * ```cpp
     * AppFramework app("MyApp");
     * app.Init(1280, 720);
     * WorkManager wm(&app);
     * MyWorkObject *wo = new MyWorkObject();   // 经 RunFramework 创建时由框架注入 ECSContext
     * wm.Run(wo);
     * ```
     */
    class AppFramework : public io::WindowEvent
    {
    private:
        OSString app_name;

        Window *win = nullptr;
        bool owns_window = true;        ///< 窗口是否由 AppFramework 创建并拥有（外部注入时为 false）
        AppInitFailure init_failure_ = AppInitFailure::None;
        ::hgl::render::vulkan::Instance *inst = nullptr;
        ::hgl::render::vulkan::Device *device = nullptr;
        ::hgl::render::vulkan::VKDebugOut *external_vulkan_debug_out = nullptr;

        scene::GraphicsContext *graphics_context = nullptr;
        scene::SwapchainModule *sc_module = nullptr;

        ecs::ECSContext *default_ecs_context = nullptr;
        std::unique_ptr<scene::RenderContext> render_context;

        // ── 方案 A / R2-E：显式关闭仲裁状态 ──────────────────────────────
        // 宿主是仲裁者而不是设备贡献者：Close() 自顶向下驱动
        // ECS → GraphicsContext → device，任何一步非终态即 leak_and_report(O1)。
        ::hgl::render::vulkan::DeviceCloseReport close_report_;
        bool in_close_ = false;             ///< 重入保护（ECS/GC 关闭期可能回调宿主）
        bool close_attempted_ = false;      ///< 宿主是否已显式尝试过关闭（析构据此区分漏调用）
        bool host_trees_destroyed_ = false; ///< 宿主拥有的依赖树是否已真正拆除

        ::hgl::render::vulkan::DeviceCloseReport CloseImpl(const ::hgl::render::vulkan::DeviceClosePolicy &policy, bool prepare_only);

    protected:

        virtual io::EventProcResult OnEvent(const io::EventHeader &header, const uint64 data) override;

        /// [框架内部接线] 仅供 AppFramework 初始化/resize 时使用。
        /// 应用代码要取"当前渲染目标"，请统一用 ecs::ECSContext::Environment().GetRenderTarget()（唯一权威入口）。
        ::hgl::render::vulkan::SwapchainRenderTarget *GetSwapchainRenderTarget()
        {
            return sc_module ? sc_module->GetRenderTarget() : nullptr;
        }
        const ::hgl::render::vulkan::SwapchainRenderTarget *GetSwapchainRenderTarget() const
        {
            return sc_module ? sc_module->GetRenderTarget() : nullptr;
        }

    public:
        explicit AppFramework(const OSString &name);
        virtual ~AppFramework();

        // Disable copy
        AppFramework(const AppFramework &) = delete;
        AppFramework &operator=(const AppFramework &) = delete;

    public:
        /**
         * Initialize application
         * Creates window, Vulkan device, graphics context, and default ECS context
         * @param w Window width
         * @param h Window height
         * @return true if successful, false otherwise
         */
        virtual bool Init(uint w, uint h);
        virtual bool Init(uint w, uint h, int argc, os_char **argv);

        /// 最近一次 Init 的失败分类；成功时为 None。
        AppInitFailure GetInitFailure() const { return init_failure_; }
        bool IsInitEnvironmentUnavailable() const { return init_failure_ == AppInitFailure::EnvironmentUnavailable; }

        /**
         * 注入外部已创建的窗口（Qt/GTK 等 GUI 后端）。
         * 注入后 AppFramework 不再创建/拥有窗口，窗口生命周期由外部管理。
         * 必须在 Init() 之前调用；原生路径无需调用（自动 CreateRenderWindow）。
         */
        bool SetExternalWindow(Window *external_win);

        /// 诊断/验证专用：注入 VKDebugOut，必须在 Init() 前调用；成功后所有权移交 Instance。
        bool SetExternalVulkanDebugOut(::hgl::render::vulkan::VKDebugOut *external_out)
        {
            if(inst || close_attempted_ || !external_out)
                return false;
            external_vulkan_debug_out = external_out;
            return true;
        }

        /**
         * Stop producers and submissions and prove GPU quiescence without retiring host resources.
         * GatePrepared permits destruction of work-object dependents while their host stays alive.
         * On failure retain those dependents; after releasing them, call Close() to finish shutdown.
         */
        ::hgl::render::vulkan::DeviceCloseReport PrepareClose(const ::hgl::render::vulkan::DeviceClosePolicy &policy = ::hgl::render::vulkan::DeviceClosePolicy::Default());

        /**
         * 显式关闭整条依赖树（方案 A / R2-E）。返回终态或阻塞态报告，永不抛异常。
         *
         * 权威次序（doc/meshlet-lod-device-lifecycle-refactor-plan.md §3.1）：
         *   StopAdmissions/StopProducers → ECS::Close → GraphicsContext::Close
         *   → 拆除宿主拥有的树 → device->Close → 仅在终态成功后销毁 device/inst。
         *
         * - 幂等：已终态时重放缓存报告（设备层自己也是重放语义）。
         * - Blocked/Error：按 O1=leak_and_report 保留依赖树与 VkDevice/VkInstance，
         *   只记审计日志并正常返回；证据被消除后可再次调用重试。
         * - 析构兜底仍走同一仲裁；若未达终态则报告并终止进程，避免成员析构破坏依赖树。
         */
        ::hgl::render::vulkan::DeviceCloseReport Close(const ::hgl::render::vulkan::DeviceClosePolicy &policy = ::hgl::render::vulkan::DeviceClosePolicy::Default());

        const ::hgl::render::vulkan::DeviceCloseReport &GetCloseReport() const { return close_report_; }

        /// 只有到达 Closed / DeviceLostFinalized 才算关闭完成。
        bool IsClosed() const { return close_report_.IsTerminalSuccess(); }

    public:
        // Event callbacks
        virtual void OnResize(uint w, uint h);

    public:
        // Application state access
        Window *GetWindow() const { return win; }
        ::hgl::render::vulkan::Device *GetDevice() const { return device; }

        // ECS access
        ecs::ECSContext *GetECSContext() { return default_ecs_context; }
        const ecs::ECSContext *GetECSContext() const { return default_ecs_context; }
    };

} // namespace hgl::app
