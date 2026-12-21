#pragma once

#include<hgl/world/WorldIncludes.h>

/**
 * OffscreenWorld —— 离屏世界（子世界）的标准设施
 *
 * 标准化阶段 C：把原先散落在 example/common/OffscreenWorldRuntime.h 的
 * "离屏 RT + 独立 ECSContext + 手工注册系统 + 手写十步渲染"收进引擎，
 * 应用侧只需描述需求即可得到一个可渲染的离屏世界。
 *
 * 典型用法：
 * @code
 *   scene::OffscreenWorldDesc d;
 *   d.width = d.height = 512;
 *   d.resource_prefix = "RTT:Offscreen";
 *   d.clear_color = GetColor4f(COLOR::LightSkyBlue, 1.0f);
 *
 *   auto offscreen = scene::OffscreenWorld::Create(gc, main_world, d);
 *
 *   Texture2D *tex = offscreen->GetColorTexture(0);
 *   offscreen->Render();            // 用 RT 上声明的清屏色
 * @endcode
 */

#include<hgl/scene/render/RenderTargetDesc.h>
#include <hgl/render/vulkan/VkFwd.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/systems/render/frame/RenderTargetSystem.h>
#include<hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include<hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/ecs/core/render/TargetPassRequest.h>

#include<memory>
#include<hgl/type/String.h>

namespace hgl::world
{

    struct OffscreenWorldDesc
    {
        uint32_t width  = 512;
        uint32_t height = 512;

        /// 子世界名（ECSContext 名）
        AnsiString name = "OffscreenWorld";

        /// GPU 资源命名前缀，用于分层追踪（同时作为 RT 名）
        AnsiString resource_prefix = "OffscreenRT";

        /// 清屏色：写入 RenderTargetDesc，成为 RT 上的权威值
        /// @note depth_only 为真时本值无意义（没有颜色附件）
        Color4f clear_color{0,0,0,1};

        /// 环境 Profile：写入 RenderTargetDesc
        ::hgl::render::EnvProfileID env_profile = ::hgl::render::kEnvProfileDefault;

        /// 仅深度附件（shadow map 等）：零颜色附件，深度渲染后处于可采样布局，
        /// 可直接 GetDepthTexture() 绑定采样
        bool depth_only = false;

        /// 是否创建深度附件。false 与 depth_only 不能同时使用；
        /// 无深度时不进行深度遮挡，适用于按绘制顺序合成的 UI 等场景。
        bool has_depth = true;

        /// 本世界 pass 的光栅化剔除模式（显式声明，引擎不做隐式推断）。
        /// @note 目标是否为深度-only 与剔除模式**无关**：深度用途若需要“渲染模型
        ///       背面”（阴影贴图），必须在这里显式写 ecs::CullMode::Front；
        ///       默认 Inherit 沿用材质配置。
        ecs::CullMode cull_mode = ecs::CullMode::Inherit;

        /// 深度格式；PF_UNDEFINED 表示由设备默认深度格式决定。
        /// has_depth 为 false 时必须保持 PF_UNDEFINED。
        VkFormat depth_format = PF_UNDEFINED;

        bool register_input_system  = false;
        bool register_camera_system = true;
    };

    /**
     * 离屏世界：持有离屏 RenderTarget + 独立 ECSContext + 必要的渲染系统
     *
     * 所有权：
     * - RT 由 RenderTargetOwnership 持有（归 RenderTargetManager 管理）
     * - ECSContext 由本对象持有，析构时 Shutdown 后释放
     *
     * 渲染：内部调用 ECSContext::RenderTo()，与主窗口路径共用同一套帧驱动
     */
    class OffscreenWorld
    {
    public:

        /// 创建离屏世界
        /// @param gc         图形上下文（与主世界共享）
        /// @param main_world 主世界，可选；提供时用于接线 RenderContext 并在渲染后恢复其 RT
        /// @param desc       描述
        /// @return 成功返回非空指针；失败返回 nullptr
        static std::unique_ptr<OffscreenWorld> Create(scene::GraphicsContext *gc,
                                                      ecs::ECSContext *main_world,
                                                      const OffscreenWorldDesc &desc = {});

        ~OffscreenWorld();

        /**
         * R2-D：显式销毁被拥有对象（原先这段顺序敏感的逻辑只写在析构里）。
         *
         * 顺序（缺一段就会踩悬垂指针）：
         * 1. 先放掉本类持有的四个系统引用（`ecs::System::context` 是裸指针，必须在
         *    ECSContext 存活时释放，否则 `~RenderSceneUBOSystem → ReleaseViewportUBO →
         *    GetBufferManager` 解引用悬垂 context，RenderToTexture 实测 AV @ 0xFEEEFEEE）；
         * 2. `world_->Close()` 达终态后才 `world_.reset()`；
         * 3. 最后 `rt_.reset()`（世界里的 RenderSystemCore 曾持其裸指针）。
         *
         * @param io_reason false 时填写未拆完的原因
         * @return true = 依赖已全部销毁（幂等，可重复调用）；
         *         false = 世界关闭未达终态，`world_` / `rt_` 保留，宿主可再次调用。
         * @note 析构时若关闭仍被阻塞，将报告并终止进程；拥有者应先显式关闭并重试。
         */
        bool DestroyDependents(AnsiString &io_reason);

        bool IsValid()const{return world_ && rt_;}

    public: // 渲染

        /// Tick + 渲染一帧，使用 RT 上声明的清屏色
        void Render(float delta_time = 0.0f);

        /// Tick + 渲染一帧，指定清屏色（覆盖 desc 中的声明）
        void Render(const Color4f &clear_color, float delta_time = 0.0f);

    public: // 就绪协同

        /**
         * 本世界的图元是否还有卡在必需资源上的（异步读盘在途）。
         *
         * 有 ⇒ 这帧即使提交了，画出来的内容是**残缺**的，不能当作 RT 的最终内容。
         */
        bool IsSceneContentReady()const;

        /// 离屏输出是否已产出可采样的内容（= `rt:<name>:*` 句柄内容就绪位）
        bool IsContentReady()const{return content_ready_;}

        /**
         * 手动声明内容已就绪。
         *
         * `Render()` 会在「绘制前所有图元资源就绪」时自动调用它；手工调用的场景是
         * 内容由本世界之外驱动（例如自己往 RT 上贴图），或调用方明确知道残缺内容可接受。
         */
        void MarkContentReady();

        /// 调整离屏 RT 尺寸（按 desc 重建纹理与 FBO）
        ///
        /// @warning 重建后 Texture2D 指针会变化：持有旧指针者必须重新
        ///          GetColorTexture() / GetDepthTexture() 并重新绑定材质，
        ///          然后重新 Render() 才有内容。
        /// @return 成功返回 true
        bool Resize(const uint32_t width, const uint32_t height);

    public: // 访问

        ::hgl::render::vulkan::IRenderTarget * GetRenderTarget ()const{return rt_.get();}
        ::hgl::render::vulkan::Texture2D *     GetColorTexture (const uint32_t index = 0)const;
        ::hgl::render::vulkan::Texture2D *     GetDepthTexture ()const;

        ecs::ECSContext *                       GetWorld        ()const{return world_.get();}
        std::shared_ptr<ecs::CameraSystem>      GetCameraSystem ()const{return camera_system_;}

    private:

        OffscreenWorld()=default;

        bool Init(scene::GraphicsContext *gc, ecs::ECSContext *main_world, const OffscreenWorldDesc &desc);

        /// 子世界的 RenderTargetSystem 会改写共享 RenderContext 的 current RT，
        /// 渲染结束后需恢复为主世界的 RT，避免主世界下一帧用到已销毁/错误的 RT
        void RestoreMainRenderContext();

    private:

        scene::GraphicsContext *   gc_              = nullptr;
        ecs::ECSContext *   main_world_      = nullptr;
        scene::RenderContext *     render_context_  = nullptr;

        /// RT 的 RAII 句柄；声明在 world_ 之前，故析构时晚于 world_ 释放
        scene::RenderTargetOwnership  rt_;

        /// 本世界 pass 的剔除模式（取自 desc，显式声明）
        ecs::CullMode       cull_mode_       = ecs::CullMode::Inherit;

        /// 离屏输出是否已产出可采样内容（生产侧就绪位，供下游 `CanRender` 使用）
        bool                content_ready_   = false;

        /// 本 RT 的名字（`RenderTargetDesc::name` 的 OSString 形式，用于寻址 rt: 句柄）
        OSString            rt_name_;

        /// 等待资源就绪的帧数（诊断用：长时间不就绪时打印一次告警）
        uint32_t            pending_frames_  = 0;

        std::unique_ptr<ecs::ECSContext> world_;

        /// R2-D：`DestroyDependents()` 的幂等位（Blocked 时保持 false 以便重试）
        bool dependents_destroyed_ = false;

        std::shared_ptr<ecs::RenderTargetSystem>            rt_system_;
        std::shared_ptr<ecs::RenderCollectSystem>  collect_system_;
        std::shared_ptr<ecs::RenderSceneUBOSystem>          ubo_system_;
        std::shared_ptr<ecs::CameraSystem>                  camera_system_;
    };//class OffscreenWorld

}//namespace hgl::world
