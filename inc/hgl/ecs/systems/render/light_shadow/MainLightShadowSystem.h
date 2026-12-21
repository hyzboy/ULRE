#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/ecs/support/storage/CameraSlotGuard.h>
#include<hgl/scene/ubo/ShadowInfo.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/CardShadowLayerTargets.h>
#include<memory>

namespace hgl::scene
{
    class RenderContext;
    struct CascadedShadowConfig;
    class CascadedShadowController;
}

namespace hgl
{

    namespace ecs
    {
        class CameraComponent;

        /**
         * MainLightShadowSystem
         *
         * **主光源（主方向光）的级联阴影托管域**。
         *
         * 2026-10-07（T6a）自 `EnvironmentSystem` 原样搬出，行为零变化。归本域的：
         * CSM 控制器 / 4 张级联 RT / 光相机与其相机槽 RAII / 级联屏蔽 / 静态缓存失效钩子
         * / `ShadowInfo` 的物化与发布。
         *
         * T6b：光源的**定义**（方向/颜色/强度/角径）已迁到**世界私有光源行**
         *   （`LightRowTable` 行 0）—— 本系统直接读该行（T6a 的
         *   `GetSystem<EnvironmentSystem>()` 临时依赖已删），并在 Enable / Disable 时把
         *   「投阴影 + 机制 + 资源索引」落回光行（影随光）。依赖方向 = **阴影读光、单向**，
         *   光源域（`LightSystem`）对本系统零依赖。见
         *   `doc/future/lighting-shadow-domain-split-plan.md` §3。
         */
        class MainLightShadowSystem : public RenderSystem
        {
        private:

            scene::RenderContext *render_context = nullptr;

            // controller 由本系统独占持有（unique_ptr）；类型在此仅前向声明，
            // 析构在 .cpp 中定义以支持不完整类型成员。
            std::unique_ptr<scene::CascadedShadowController> shadow_controller;
            scene::RenderTargetOwnership cascade_rts[scene::kMaxShadowCascades]{};
            std::shared_ptr<CameraComponent> light_camera;

            /// 光相机占的**本世界**相机槽的 RAII 拥有者（C3）：Enable 申请、Disable/系统销毁归还
            CameraSlotGuard light_camera_slot;
            bool shadow_enabled = false;
            uint32_t cascade_mask = 0; // bit c == 1 表示屏蔽级联 c
            uint32_t cascade_handles[scene::kMaxShadowCascades] = {};
            float cascade_depth_range[scene::kMaxShadowCascades] = {};

            // A3：上次消费的 static_scene_revision——与 context 当前值不等即
            // 静态级联失效重建一次，随后追平不再触发。
            uint64_t consumed_static_scene_revision = 0;
            uint64_t consumed_instance_shadow_revision = 0;
            bool consumed_shadow_light_valid = false;
            float consumed_shadow_light_dir[3] = { 0.0f, 0.0f, 0.0f };

            /// 主光被禁用（光行 flags 无 enabled）时的**一次性**告警闩：不刷屏、也不静默。
            bool disabled_light_reported = false;

            // P3C: per-cascade dedicated two-layer owner targets and internal
            // partition publication diagnostics. Default disabled keeps the
            // legacy ordinary-depth path and public exclude_self rejection.
            scene::render::CardShadowLayerTargets card_layer_targets[scene::kMaxShadowCascades];
            bool internal_card_shadow_partition_enabled = false;
            bool consumed_card_partition_enabled = false;
            uint32_t shadow_cascade_count = 0;
            uint32_t card_partition_published_mask = 0;
            uint32_t card_partition_fallback_mask = 0;
            uint32_t card_partition_unavailable_mask = 0;
            uint32_t card_partition_fallback_logged_mask = 0;
            uint32_t card_partition_unavailable_logged_mask = 0;
            uint64_t card_layer_pass_count = 0;

            // Test-only fault injection bits: 0=Layer1, 1=Layer2, 2=legacy fallback.
            uint32_t forced_card_partition_failure_mask = 0;

            friend struct MainLightShadowSystemTestAccess;

            bool EnsureCardShadowLayerTargets();

        public:

            MainLightShadowSystem(const std::string &name = "MainLightShadowSystem");
            ~MainLightShadowSystem() override;

            void SetRenderContext(scene::RenderContext *ctx) { render_context = ctx; }

            // 编辑影子数据（T6b/P4：CPU 权威在**世界** `ECSContext::shadow_info`，
            // 本系统只是写者；设备侧提交点 = `ECSContext::CommitShadowInfo`）
            scene::ShadowInfo *EditShadow();

            void SetShadow(const scene::ShadowInfo &info);

            // ── 主光源级联阴影自动化托管 ──
            bool EnableMainLightShadow(const scene::CascadedShadowConfig &config, uint32_t shadow_map_size = 1024);
            void DisableMainLightShadow();
            bool IsMainLightShadowEnabled() const { return shadow_enabled; }

            // A3：静态级联滚动缓存（CSM 1..N）的失效钩子。
            // 静态物体的 L2W 变更已由 TransformSystem 检出并经
            // WorldSpatialState::static_scene_revision 自动触发；本 API 供引擎外信号
            // 使用——运行时新增/删除静态物体、替换其材质/贴图等不经
            // TransformSystem 的变更，调用后下一帧静态级联全量重建。
            void InvalidateMainLightStaticShadowCache();

            // ── 调试与调优：级联屏蔽控制（支持运行时关闭/打开指定层） ──
            void SetCascadeMask(uint32_t mask) { cascade_mask = mask; }
            uint32_t GetCascadeMask() const { return cascade_mask; }
            void SetCascadeEnabled(uint32_t c, bool enabled)
            {
                if (c < scene::kMaxShadowCascades)
                {
                    if (enabled) cascade_mask &= ~(1u << c);
                    else cascade_mask |= (1u << c);
                }
            }
            bool IsCascadeEnabled(uint32_t c) const
            {
                return (c < scene::kMaxShadowCascades) && ((cascade_mask & (1u << c)) == 0);
            }

            scene::CascadedShadowController *GetShadowController() const { return shadow_controller.get(); }
            ::hgl::render::vulkan::IRenderTarget *GetCascadeRenderTarget(uint32_t cascade_index) const;

            /// Internal/test switch for the P3C CSM card partition path. Public
            /// card-shadow policy remains legacy plus explicit exclude_self
            /// rejection until the later cache/acceptance tasks. Enabling it
            /// forces full cascade redraws for ordinary and card layers using
            /// the same light matrices and mobility filter.
            void SetInternalCardShadowPartitionEnabled(bool enabled);
            bool IsInternalCardShadowPartitionEnabled() const
            {
                return internal_card_shadow_partition_enabled;
            }
            const scene::render::CardShadowLayerTargets *GetCardShadowLayerTargets(
                uint32_t cascade_index) const
            {
                return (cascade_index < scene::kMaxShadowCascades)
                    ? &card_layer_targets[cascade_index] : nullptr;
            }
            uint32_t GetCardShadowPartitionPublishedMask() const { return card_partition_published_mask; }
            uint32_t GetCardShadowPartitionFallbackMask() const { return card_partition_fallback_mask; }
            uint32_t GetCardShadowPartitionUnavailableMask() const { return card_partition_unavailable_mask; }
            uint64_t GetCardShadowLayerPassCount() const { return card_layer_pass_count; }
            float GetCascadeDepthRange(uint32_t cascade_index) const
            {
                return (cascade_index < scene::kMaxShadowCascades) ? cascade_depth_range[cascade_index] : 0.0f;
            }

            /// 驱动主光源阴影 Pass（全自动解算 4 级联、更新 UBO 并光栅化深度图）
            void RenderMainLightShadowPass(CameraComponent *main_camera, float deltaTime);
        };
    }//namespace ecs
}//namespace hgl
