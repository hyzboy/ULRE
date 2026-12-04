#pragma once

#include <hgl/graph/ubo/EnvironmentInfo.h>
#include <hgl/type/String.h>

namespace hgl
{
    namespace graph
    {
        class VulkanDevice;
        class IRenderTarget;
        class GraphicsContext;
        class RenderContext;
        class EnvironmentManager;
    }

    namespace ecs
    {
        class WorldRenderEnvironment
        {
        private:
            hgl::graph::VulkanDevice *gpu_device = nullptr;
            hgl::graph::IRenderTarget *render_target = nullptr;
            hgl::graph::GraphicsContext *graphics_context = nullptr;
            hgl::graph::RenderContext *render_context = nullptr;

            hgl::graph::EnvProfileID env_profile = hgl::graph::kEnvProfileDefault;
            bool env_profile_explicit = false;
            bool env_profile_owned = false;

        public:
            hgl::graph::VulkanDevice *GetGPUDevice() const { return gpu_device; }
            void SetGPUDevice(hgl::graph::VulkanDevice *device) { gpu_device = device; }

            hgl::graph::IRenderTarget *GetRenderTarget() const { return render_target; }
            void SetRenderTarget(hgl::graph::IRenderTarget *target) { render_target = target; }

            hgl::graph::GraphicsContext *GetGraphicsContext();
            void SetGraphicsContext(hgl::graph::GraphicsContext *context) { graphics_context = context; }

            hgl::graph::RenderContext *GetRenderContext() const { return render_context; }
            void SetRenderContext(hgl::graph::RenderContext *context) { render_context = context; }

            hgl::graph::EnvProfileID GetEnvProfileID() const;
            hgl::graph::EnvProfileID GetExplicitEnvProfileID() const { return env_profile; }
            bool IsEnvProfileExplicit() const { return env_profile_explicit; }

            const hgl::graph::GraphicsContext *GetGraphicsContext() const;
            hgl::graph::EnvironmentManager *ResolveEnvManager() const;
            bool IsGPUQuiescent() const;

            /// R3-G 行退休/回收的**完成凭据时钟**：主图形队列「已成功提交」次数
            /// （`DeviceQueue::GetSubmitCount`，失败或未提交的帧不推进）。
            /// 无 render_target/队列时返回 0（fail-closed：0+delay 的退休永远等不到到期）。
            uint64_t GetGraphicsSubmitSerial() const;

            /// R5-c 的**已证明完成**水位线（`DeviceQueue::GetProvenCompletedSerial`）：
            /// 与 `GetGraphicsSubmitSerial` 同一个域，但只统计「连续前缀已由 fence 证明」的提交。
            /// 有界退休的回收泵只认它；无 render_target/队列时返回 0（= 没有凭据）。
            uint64_t GetProvenCompletedSerial() const;
            hgl::graph::EnvProfileID CreateEnvProfile(const AnsiString &name,
                                                      const hgl::graph::EnvironmentInfo &init);
            void SetEnvProfileID(hgl::graph::EnvProfileID id, bool take_ownership);
            void ReleaseOwnedEnvProfile();
            const AnsiString &GetAmbientProviderName() const;

            void ResetEnvProfile();
            bool IsEnvProfileOwned() const { return env_profile_owned; }
        };
    }
}
