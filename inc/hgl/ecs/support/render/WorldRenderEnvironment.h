#pragma once

#include <hgl/scene/ubo/EnvironmentInfo.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/type/String.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class GraphicsContext;
    class RenderContext;
    class EnvironmentManager;
}

namespace hgl
{

    namespace ecs
    {
        /// 目标借用（与 `hgl::scene::RenderTargetBorrow` 是同一类型）：此处只声明由
        /// core 模板实例化的同义别名，避免为一句返回类型引入管理器的重量级头文件。
        using RenderTargetBorrow = hgl::ResourceBorrow<hgl::RenderTargetTag, hgl::render::vulkan::IRenderTarget>;

        class WorldRenderEnvironment
        {
        private:
            hgl::render::vulkan::Device *gpu_device = nullptr;
            hgl::render::vulkan::IRenderTarget *render_target = nullptr;
            /// 当前目标的**身份**（rh4-target-consumers）：离屏目标由
            /// `RenderTargetManager` 注册，因此有代际句柄；swapchain 目标归
            /// `SwapchainModule` 所有、不在该注册表内，句柄恒无效。
            hgl::RenderTargetHandle    render_target_handle;
            hgl::scene::GraphicsContext *graphics_context = nullptr;
            hgl::scene::RenderContext *render_context = nullptr;

            hgl::render::EnvProfileID env_profile = hgl::render::kEnvProfileDefault;
            bool env_profile_explicit = false;
            bool env_profile_owned = false;

        public:
            hgl::render::vulkan::Device *GetGPUDevice() const { return gpu_device; }
            void SetGPUDevice(hgl::render::vulkan::Device *device) { gpu_device = device; }

            hgl::render::vulkan::IRenderTarget *GetRenderTarget() const { return render_target; }

            /// 设置当前目标，并同步刷新它的身份（离屏目标有身份，swapchain 目标没有）。
            void SetRenderTarget(hgl::render::vulkan::IRenderTarget *target);

            /// 当前目标身份。无效 ⇒ 要么没有目标，要么目标是 swapchain（外部拥有）。
            const hgl::RenderTargetHandle &GetRenderTargetHandle() const { return render_target_handle; }

            /// 生产借用：借用期内该目标不会被 `Destroy` 掉（借用中整体拒绝销毁）。
            /// swapchain 目标没有身份 ⇒ 返回空租约，调用方退回使用 `GetRenderTarget()`
            /// 的外部拥有指针（其生命周期由 `SwapchainModule` 保证）。
            RenderTargetBorrow BorrowRenderTarget();

            /// 诊断用无租约解析（计入 unleased_peek）：不得跨帧持有。
            hgl::render::vulkan::IRenderTarget *ResolveRenderTargetForDiagnostics();

            hgl::scene::GraphicsContext *GetGraphicsContext();
            void SetGraphicsContext(hgl::scene::GraphicsContext *context) { graphics_context = context; }

            hgl::scene::RenderContext *GetRenderContext() const { return render_context; }
            void SetRenderContext(hgl::scene::RenderContext *context) { render_context = context; }

            hgl::render::EnvProfileID GetEnvProfileID() const;
            hgl::render::EnvProfileID GetExplicitEnvProfileID() const { return env_profile; }
            bool IsEnvProfileExplicit() const { return env_profile_explicit; }

            const hgl::scene::GraphicsContext *GetGraphicsContext() const;
            hgl::scene::EnvironmentManager *ResolveEnvManager() const;
            bool IsGPUQuiescent() const;

            /// R3-G 行退休/回收的**完成凭据时钟**：主图形队列「已成功提交」次数
            /// （`Queue::GetSubmitCount`，失败或未提交的帧不推进）。
            /// 无 render_target/队列时返回 0（fail-closed：0+delay 的退休永远等不到到期）。
            uint64_t GetGraphicsSubmitSerial() const;

            /// R5-c 的**已证明完成**水位线（`Queue::GetProvenCompletedSerial`）：
            /// 与 `GetGraphicsSubmitSerial` 同一个域，但只统计「连续前缀已由 fence 证明」的提交。
            /// 有界退休的回收泵只认它；无 render_target/队列时返回 0（= 没有凭据）。
            uint64_t GetProvenCompletedSerial() const;
            hgl::render::EnvProfileID CreateEnvProfile(const AnsiString &name,
                                                      const hgl::scene::EnvironmentInfo &init);
            void SetEnvProfileID(hgl::render::EnvProfileID id, bool take_ownership);
            void ReleaseOwnedEnvProfile();
            const AnsiString &GetAmbientProviderName() const;

            void ResetEnvProfile();
            bool IsEnvProfileOwned() const { return env_profile_owned; }
        };
    }
}
