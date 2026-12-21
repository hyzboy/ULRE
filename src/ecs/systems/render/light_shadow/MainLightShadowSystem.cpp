#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include<hgl/ecs/support/render/RenderProfileRuntime.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/support/storage/CameraInfoStorage.h>
#include<hgl/ecs/support/storage/CameraSlotGuard.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/core/render/TargetPassRequest.h>
#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/render/shadow/CascadedShadowController.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include <cstdlib>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/util/hash/FNV1a.h>

namespace hgl::ecs
{
    MainLightShadowSystem::MainLightShadowSystem(const std::string &name)
        : RenderSystem(name)
        , shadow_controller()
        , shadow_enabled(false)
    {
        SetExecutionPhase(ExecutionPhase::RenderPreBeginFrame);
    }

    MainLightShadowSystem::~MainLightShadowSystem()
    {
        DisableMainLightShadow();
    }

    // T6b/P4：影子数据的 CPU 权威在**世界**（`ECSContext::shadow_info`），不再挂 env profile。
    // 本系统只是它的写者（prepass 里逐帧解算级联），GPU 侧由提交点的
    // `ECSContext::CommitShadowInfo` 写本帧槽。
    scene::ShadowInfo *MainLightShadowSystem::EditShadow()
    {
        return context ? context->RenderData().EditShadow() : nullptr;
    }

    void MainLightShadowSystem::SetShadow(const scene::ShadowInfo &info)
    {
        if (context)
            context->RenderData().SetShadow(info);
    }

    bool MainLightShadowSystem::EnableMainLightShadow(const scene::CascadedShadowConfig &config, uint32_t shadow_map_size)
    {
        if (shadow_enabled)
            DisableMainLightShadow();

        scene::GraphicsContext *gc = nullptr;
        if (render_context)
            gc = render_context->GetGraphicsContext();
        else if (context)
            gc = context->Environment().GetGraphicsContext();

        if (!gc)
        {
            MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] EnableMainLightShadow failed: GraphicsContext unavailable");
            return false;
        }

        auto *rtm = gc->GetRenderTargetManager();
        auto *btm = gc->GetBindlessTextureManager();
        if (!rtm || !btm)
        {
            MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] EnableMainLightShadow failed: RenderTargetManager or BindlessTextureManager unavailable");
            return false;
        }

        shadow_controller = std::make_unique<scene::CascadedShadowController>();
        shadow_controller->SetConfig(config);

        // 只建**配置里声明**的级联数（1..kMaxShadowCascades）。为什么不能一律建满 4：
        // 每个级联 RT 独立管理自己的私有在途提交，不再占用任何全局帧槽带。
        // 少建的级联：`cascade_rts[c] == nullptr`（渲染循环跳过）+ `cascade_handles[c] == 0`
        //（shader 侧"该级无阴影"哨兵）⇒ 等价于"该级不参与"，不是半残状态。
        const uint32_t cascade_count =
            (config.cascade_count > 0 && config.cascade_count <= scene::kMaxShadowCascades)
            ? config.cascade_count : scene::kMaxShadowCascades;
        shadow_cascade_count = cascade_count;

        for (uint32_t c = 0; c < cascade_count; ++c)
        {
            scene::RenderTargetDesc desc = scene::RenderTargetDesc::OffscreenDepthOnly(
                shadow_map_size, shadow_map_size,
                AnsiString("CSM_Cascade_") + AnsiString::numberOf(c),
                PF_D32F);

            cascade_rts[c] = rtm->Create(desc);
            if (!cascade_rts[c] || !cascade_rts[c]->hasDepth())
            {
                MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] EnableMainLightShadow: failed to create depth RT for cascade {}", c);
                DisableMainLightShadow();
                return false;
            }

            auto *depth_tex = cascade_rts[c]->GetDepthTexture();
            if (!depth_tex)
            {
                MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] EnableMainLightShadow: depth texture null for cascade {}", c);
                DisableMainLightShadow();
                return false;
            }

            cascade_handles[c] = btm->RegisterTexture(depth_tex);
            shadow_controller->SetCascadeTexture(c, cascade_handles[c], 0);
        }

        // 光相机 = **世界相机表里的一个槽 + 一个宿主**（槽账目的唯一真源 = `CameraInfoStorage`）：
        // 槽由 `light_camera_slot` 这个 RAII guard 持有 —— 构造（Enable）申请、Disable / 本系统
        // 销毁时 Reset 归还，不需要第二套记账、也不用手工 Acquire/Release。
        // 槽耗尽（上限 16、不扩容）时 guard 报错且 invalid ⇒ 相机保持无槽（发布被跳过 + 一次性告警），
        // 而不是按越界行号写到别的世界去。
        light_camera = std::make_shared<CameraComponent>("AutoCSMLightCamera");
        light_camera->is_main_camera = false;

        light_camera_slot = CameraSlotGuard(context, light_camera, "AutoCSMLightCamera");

        // A3：以 Enable 时刻的 revision 为消费基线，避免启用后第一帧立即
        // 多做一次静态级联全量重建。
        consumed_static_scene_revision = context ? context->Spatial().GetStaticSceneRevision() : 0;

        // 影随光（T6b）：在主光行上落「投阴影 + 机制 = CSM + 资源索引 0（本世界唯一一份影子数据）」。
        // 光行是影子的**归属方**（阴影从属于光源），本系统只是机制的执行者。
        if (context)
        {
            if (auto *row = context->RenderData().Lights().Row(scene::kMainLightRowIndex))
            {
                scene::LightRow light = *row;

                light.flags       |= scene::kLightFlagCastShadow;
                light.shadow_kind  = uint32_t(scene::LightShadowKind::CSM);
                light.shadow_index = 0;

                context->RenderData().Lights().SetRow(scene::kMainLightRowIndex, light);
            }
        }

        disabled_light_reported = false;
        consumed_instance_shadow_revision = 0;
        consumed_shadow_light_valid = false;

        shadow_enabled = true;
        if (internal_card_shadow_partition_enabled)
        {
            if (!EnsureCardShadowLayerTargets())
                MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] card partition targets unavailable after enable; partition will fail closed/fallback");
        }
        MLogInfoF(ECSRenderSystems,"[MainLightShadowSystem] Main light shadow enabled successfully (4 cascades, size={})", shadow_map_size);
        return true;
    }

    void MainLightShadowSystem::DisableMainLightShadow()
    {
        for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
        {
            card_layer_targets[c].Reset();
            cascade_rts[c].reset();
            cascade_handles[c] = 0;
            cascade_depth_range[c] = 0.0f;
        }
        card_partition_published_mask = 0;
        card_partition_fallback_mask = 0;
        card_partition_unavailable_mask = 0;
        card_partition_fallback_logged_mask = 0;
        card_partition_unavailable_logged_mask = 0;
        card_layer_pass_count = 0;
        consumed_card_partition_enabled = false;
        shadow_cascade_count = 0;
        if (context)
        {
            if (auto *pipeline = context->PipelineRegistry().Get(InstanceRenderPipeline::kName))
                if (auto *instance = dynamic_cast<InstanceRenderPipeline *>(pipeline))
                    instance->SetCardShadowPartitionEnabled(false);
        }

        shadow_controller.reset();

        // 归还光相机占的**本世界**相机槽：槽由 guard 持有 ⇒ Reset 即对称归还（账目里那一条随之清空）。
        // 世界槽上限 16、超限报错不扩容：每次 Enable/Disable 泄漏一槽迟早把槽位顶满。
        light_camera_slot.Reset();
        light_camera.reset();

        // 影随光（T6b）：光行上的阴影开关随机制一起清（不投阴影 / 机制 None / 索引归零）
        if (context)
        {
            if (auto *row = context->RenderData().Lights().Row(scene::kMainLightRowIndex))
            {
                scene::LightRow light = *row;

                light.flags       &= ~scene::kLightFlagCastShadow;
                light.shadow_kind  = uint32_t(scene::LightShadowKind::None);
                light.shadow_index = 0;

                context->RenderData().Lights().SetRow(scene::kMainLightRowIndex, light);
            }
        }

        shadow_enabled = false;
    }

    ::hgl::render::vulkan::IRenderTarget *MainLightShadowSystem::GetCascadeRenderTarget(uint32_t cascade_index) const
    {
        if (cascade_index < scene::kMaxShadowCascades)
            return cascade_rts[cascade_index].get();
        return nullptr;
    }

    void MainLightShadowSystem::SetInternalCardShadowPartitionEnabled(bool enabled)
    {
        if (internal_card_shadow_partition_enabled == enabled)
            return;
        internal_card_shadow_partition_enabled = enabled;
        consumed_card_partition_enabled = enabled;
        if (shadow_controller)
            shadow_controller->InvalidateStaticCache();

        if (!enabled)
        {
            for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
                card_layer_targets[c].Reset();
            card_partition_published_mask = 0;
            card_partition_fallback_mask = 0;
            card_partition_unavailable_mask = 0;
            card_partition_fallback_logged_mask = 0;
            card_partition_unavailable_logged_mask = 0;
            if (context)
            {
                if (auto *pipeline = context->PipelineRegistry().Get(InstanceRenderPipeline::kName))
                    if (auto *instance = dynamic_cast<InstanceRenderPipeline *>(pipeline))
                        instance->SetCardShadowPartitionEnabled(false);
                if (auto *shadow_info = context->RenderData().EditShadow())
                    for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
                    {
                        shadow_info->cascades[c].card_depth_tex = math::Vector4u(0);
                        shadow_info->cascades[c].card_owner_tex = math::Vector4u(0);
                    }
            }
            return;
        }

        if (shadow_enabled)
        {
            if (!EnsureCardShadowLayerTargets())
                MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] card partition targets unavailable; partition will fail closed/fallback");
        }
        if (context)
        {
            if (auto *pipeline = context->PipelineRegistry().Get(InstanceRenderPipeline::kName))
                if (auto *instance = dynamic_cast<InstanceRenderPipeline *>(pipeline))
                    instance->SetCardShadowPartitionEnabled(true);
        }
    }

    bool MainLightShadowSystem::EnsureCardShadowLayerTargets()
    {
        if (!context)
            return false;
        scene::GraphicsContext *gc = nullptr;
        if (render_context)
            gc = render_context->GetGraphicsContext();
        if (!gc)
            gc = context->Environment().GetGraphicsContext();
        if (!gc)
            return false;
        auto *btm = gc->GetBindlessTextureManager();
        if (!btm)
            return false;

        for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
        {
            if (!IsCascadeEnabled(c) || !cascade_rts[c].get())
            {
                card_layer_targets[c].Reset();
                continue;
            }
            auto *rt = cascade_rts[c].get();
            const VkExtent2D extent = rt->GetExtent();
            if (extent.width == 0u || extent.height == 0u)
                return false;
            auto &targets = card_layer_targets[c];
            if (targets.IsValid()
             && targets.GetWidth() == extent.width
             && targets.GetHeight() == extent.height)
                continue;
            if (!targets.Create(gc, extent.width, extent.height,
                                AnsiString("CSM_CardLayer_") + AnsiString::numberOf(c)))
            {
                MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] failed to create card layer targets for cascade {}", c);
                return false;
            }
            for (uint32_t layer = 1u; layer <= 2u; ++layer)
            {
                ::hgl::render::vulkan::IRenderTarget *layer_rt = targets.GetTarget(layer);
                ::hgl::render::vulkan::Texture2D *owner = layer_rt ? layer_rt->GetColorTexture(0) : nullptr;
                ::hgl::render::vulkan::Texture2D *depth = layer_rt ? layer_rt->GetDepthTexture() : nullptr;
                if (!layer_rt || !owner || !depth
                 || owner->GetFormat() != VK_FORMAT_R32G32B32A32_SFLOAT
                 || depth->GetFormat() != VK_FORMAT_D32_SFLOAT
                 || owner->GetWidth() != extent.width || owner->GetHeight() != extent.height
                 || depth->GetWidth() != extent.width || depth->GetHeight() != extent.height
                 || targets.GetOwnerHandle(layer) == 0u
                 || targets.GetDepthHandle(layer) == 0u)
                {
                    MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] card layer {} format/view/handle validation failed for cascade {}",
                              layer, c);
                    targets.Reset();
                    return false;
                }
            }
        }
        return true;
    }

    void MainLightShadowSystem::InvalidateMainLightStaticShadowCache()
    {
        // 双通道失效：控制器缓存立即作废（下帧 Update 全量重建），revision
        // 消费点前移防止随后到达的 TransformSystem 旧信号重复触发。
        // shadow_enabled == false 时也递增 context revision：Enable 的基线
        // 取的是"当时"值，提前 bump 的变更信号会在启用后被消费。
        if (shadow_controller)
            shadow_controller->InvalidateStaticCache();

        if (context)
        {
            context->Spatial().BumpStaticSceneRevision();
            consumed_static_scene_revision = context->Spatial().GetStaticSceneRevision();
        }
    }

    void MainLightShadowSystem::RenderMainLightShadowPass(CameraComponent *main_camera, float deltaTime)
    {
        auto *profile_runtime = profile::RenderProfileRuntime::Current();
        profile::SpanContext profile_context;
        if (profile_runtime)
            profile_context = profile_runtime->MakeContext(reinterpret_cast<uint64_t>(this), 0, 0,
                static_cast<uint64_t>(profile::RenderProfileMetric::ElementRecord), 0);
        profile::RenderProfileScope profile_scope(profile_runtime,
            profile::RenderProfileMetric::ElementRecord, profile_context);

        // 批 1.3 C4：本 pass 目前不消费帧时间（形参按调用契约保留）——显式丢弃，
        // 与 TransformSystem.cpp 的 `(void)deltaTime;`、MaterialData.cpp 的 `(void)material_program;` 同一写法。
        (void)deltaTime;

        if (!shadow_enabled || !shadow_controller || !context || !main_camera || !light_camera)
            return;

        // CSM belongs to the exact main view frozen by the outer managed frame.
        // A raw camera pointer or whichever camera happens to be active last is
        // never sufficient: the observer entity identity/generation must still
        // resolve to this exact camera in this world, otherwise proxy selection
        // stays disabled and the original models cast shadows.
        const ObserverViewSnapshot &owner_snapshot = context->Runner().GetObserverViewSnapshot();
        bool observation_owner_valid = false;
        uint64_t observation_owner_identity = 0u;
        if (main_camera && owner_snapshot.valid && owner_snapshot.observer_identity != 0u)
        {
            const EntityID observer_id(
                static_cast<uint32_t>(owner_snapshot.observer_identity & 0xffffffffull),
                static_cast<uint32_t>(owner_snapshot.observer_identity >> 32u));
            const void *world_identity = context->RenderData().GetWorldIdentity();
            const uint64_t expected_world = context->Runner().GetRenderDiagnosticWorldID() != 0u
                ? context->Runner().GetRenderDiagnosticWorldID()
                : static_cast<uint64_t>(reinterpret_cast<uintptr_t>(context));
            observation_owner_valid = owner_snapshot.outer_epoch != 0u
                && owner_snapshot.logical_view_identity != 0u
                && owner_snapshot.world_identity == expected_world
                && observer_id.IsValid()
                && main_camera->GetOwnerID() == observer_id
                && context->GetCameraByEntity(observer_id) == main_camera
                && (main_camera->world_owner == nullptr || main_camera->world_owner == world_identity);
            if (observation_owner_valid)
                observation_owner_identity = ComputeShadowObservationOwnerIdentity(owner_snapshot.observer_identity);
        }
        auto tag_shadow_owner = [&](TargetPassRequest &req, uint32_t cascade, uint32_t pass_kind)
        {
            const ObserverViewSnapshot &snapshot = context->Runner().GetObserverViewSnapshot();
            req.shadow_owner = ShadowObservationOwner{};
            req.shadow_owner.explicit_owner = true;
            req.shadow_owner.valid = observation_owner_valid
                && snapshot.valid
                && snapshot.observer_identity == owner_snapshot.observer_identity
                && snapshot.outer_epoch == owner_snapshot.outer_epoch
                && snapshot.logical_view_identity == owner_snapshot.logical_view_identity;
            req.shadow_owner.owner_identity = observation_owner_identity;
            req.shadow_owner.outer_epoch = owner_snapshot.outer_epoch;
            req.shadow_owner.observer_view_identity = owner_snapshot.logical_view_identity;
            req.shadow_owner.cascade_index = cascade;
            req.shadow_owner.cascade_count = scene::kMaxShadowCascades;
            req.shadow_owner.pass_kind = pass_kind;
        };

        auto *shadow_info = context->RenderData().EditShadow();
        if (!shadow_info)
            return;

        // 光源定义 = **本世界的光源行 0**（T6b；写者是 `LightSystem`，本系统只读 —— 阴影从属于
        // 光源、单向依赖）。不经 `GetSystem<LightSystem>()` 取，避免反向依赖：行表归世界所有。
        const auto *light_row = context->RenderData().Lights().Row(scene::kMainLightRowIndex);
        if (!light_row || (light_row->flags & scene::kLightFlagEnabled) == 0)
        {
            if (!disabled_light_reported)
            {
                disabled_light_reported = true;
                MLogWarningF(ECSRenderSystems,"[MainLightShadowSystem] 主方向光未启用（光行 0 的 flags 缺 enabled）⇒ 本帧跳过阴影解算；请经 LightSystem 点亮主光");
            }

            return;
        }

        // 光行约定：direction 指向**光源**；CSM 解算要的是「光源到表面」的方向 ⇒ 取反
        const auto &to_light = light_row->direction_intensity;
        const float len2 = to_light.x * to_light.x + to_light.y * to_light.y + to_light.z * to_light.z;
        if (!std::isfinite(len2) || len2 <= 1.0e-12f)
        {
            if (!disabled_light_reported)
            {
                disabled_light_reported = true;
                MLogWarningF(ECSRenderSystems,"[MainLightShadowSystem] 主方向光方向非法或为零向量 ⇒ 本帧跳过阴影解算");
            }
            return;
        }
        const float inv_len = 1.0f / std::sqrt(len2);
        const float nx = to_light.x * inv_len;
        const float ny = to_light.y * inv_len;
        const float nz = to_light.z * inv_len;
        if (!consumed_shadow_light_valid
         || std::fabs(consumed_shadow_light_dir[0] - nx) > 1.0e-5f
         || std::fabs(consumed_shadow_light_dir[1] - ny) > 1.0e-5f
         || std::fabs(consumed_shadow_light_dir[2] - nz) > 1.0e-5f)
        {
            // Static directional-light shadows depend on sun direction (including
            // sun-facing card orientation), not only on static transforms.
            if (consumed_shadow_light_valid && shadow_controller)
                shadow_controller->InvalidateStaticCache();
            consumed_shadow_light_dir[0] = nx;
            consumed_shadow_light_dir[1] = ny;
            consumed_shadow_light_dir[2] = nz;
            consumed_shadow_light_valid = true;
        }
        math::Vector3f light_dir_math(-nx, -ny, -nz);

        // 主相机当前视锥数据
        scene::Camera main_cam;
        main_cam.pos = main_camera->position;
        main_cam.viewDirection = main_camera->forward;
        main_cam.world_up = main_camera->world_up;
        main_cam.fovY = main_camera->fov > 0.0f ? main_camera->fov : 60.0f;
        main_cam.znear = main_camera->near_plane > 0.0f ? main_camera->near_plane : 0.1f;
        main_cam.zfar = main_camera->far_plane > 0.0f ? main_camera->far_plane : 500.0f;

        const auto *vp = main_camera->viewport_info;
        const float aspect = (vp && vp->GetViewportHeight() > 0)
            ? vp->GetAspectRatio()
            : (16.0f / 9.0f);

        // A3：TransformSystem 在 TickTransform 检出 Static transform 变更时
        // 递增 static_scene_revision（含位置/旋转/缩放/父子/Mobility）。此处
        // 比对消费：revision 前移即失效静态级联缓存，当帧 prepass 全量重建，
        // 随后追平不再触发。static 级联的"静态"前提由该钩子兜底——否则
        // 相机静止时缓存的旧深度永不刷新。
        if (context)
        {
            const uint64_t revision = context->Spatial().GetStaticSceneRevision();
            if (revision != consumed_static_scene_revision)
            {
                shadow_controller->InvalidateStaticCache();
                consumed_static_scene_revision = revision;
                MLogInfoF(ECSRenderSystems,"[MainLightShadowSystem] static scene revision {} -> invalidating static cascade cache",
                         static_cast<unsigned long long>(revision));
            }
        }

        InstanceRenderPipeline *instance_pipeline = nullptr;
        if (auto *pipeline = context->PipelineRegistry().Get(InstanceRenderPipeline::kName))
        {
            if (auto *instance = dynamic_cast<InstanceRenderPipeline *>(pipeline))
            {
                instance_pipeline = instance;
                // GetShadowCasterRevision synchronizes entity card proxies so
                // their public exclude_self config is visible below.
                const uint64_t instance_revision = instance->GetShadowCasterRevision();
                if (instance_revision != consumed_instance_shadow_revision)
                {
                    shadow_controller->InvalidateStaticCache();
                    consumed_instance_shadow_revision = instance_revision;
                }
            }
        }

        const bool effective_card_partition = internal_card_shadow_partition_enabled
            || (instance_pipeline && instance_pipeline->HasPublicCardSelfExclusion());
        if (effective_card_partition != consumed_card_partition_enabled)
        {
            consumed_card_partition_enabled = effective_card_partition;
            shadow_controller->InvalidateStaticCache();
            if (!effective_card_partition)
            {
                for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
                    card_layer_targets[c].Reset();
            }
        }
        if (instance_pipeline)
            instance_pipeline->SetCardShadowPartitionEnabled(effective_card_partition);

        // P4A: ordinary depth and both card layers share the same cascade
        // update decision (full / cache-hit / dirty strips). Recreated targets
        // invalidate the controller so cached old contents are never treated as
        // a complete snapshot.
        if (effective_card_partition)
        {
            uint32_t valid_before = 0u;
            for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
                if (card_layer_targets[c].IsValid())
                    valid_before |= (1u << c);
            EnsureCardShadowLayerTargets();
            for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
                if (card_layer_targets[c].IsValid() && (valid_before & (1u << c)) == 0u)
                    shadow_controller->InvalidateStaticCache();
        }

        scene::CascadeUpdateResult updates[scene::kMaxShadowCascades];
        shadow_controller->Update(main_cam, aspect, light_dir_math, *shadow_info, updates);

        for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
            cascade_depth_range[c] = updates[c].depth_range;

        // 级联屏蔽处理：若某级被关闭，将 shadow_tex 置 0，使 Shader 判定该级全受光（无阴影）
        uint32_t active_global_tex = 0;
        for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
        {
            shadow_info->cascades[c].card_depth_tex = math::Vector4u(0);
            shadow_info->cascades[c].card_owner_tex = math::Vector4u(0);
            if (!IsCascadeEnabled(c))
            {
                shadow_info->cascades[c].shadow_tex = math::Vector4u(0);
            }
            else if (active_global_tex == 0)
            {
                active_global_tex = cascade_handles[c];
            }
        }

        shadow_info->shadow_tex.x = active_global_tex;

        card_partition_published_mask = 0;
        card_partition_fallback_mask = 0;
        card_partition_unavailable_mask = 0;
        if (effective_card_partition)
        {
            for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
            {
                if (c >= shadow_cascade_count || !IsCascadeEnabled(c))
                    continue;
                auto &cascade = shadow_info->cascades[c];
                const auto &res = updates[c];
                auto *rt = cascade_rts[c].get();
                if (!rt)
                {
                    cascade.card_depth_tex = math::Vector4u(1u, 0u, 0u, 0u);
                    cascade.card_owner_tex = math::Vector4u(0);
                    card_partition_unavailable_mask |= (1u << c);
                    continue;
                }

                const bool full_update = (c == 0 || res.need_full_update);
                const int mobility_filter = c == 0
                    ? (shadow_controller->GetConfig().c0_dynamic_overlay
                        ? static_cast<int>(Mobility::Movable) : -1)
                    : static_cast<int>(Mobility::Static);

                bool has_casters = false;
                bool resources_ready = true;
                bool identities_ready = true;
                if (instance_pipeline)
                    instance_pipeline->QueryCardShadowCasters(mobility_filter,
                                                              has_casters,
                                                              resources_ready,
                                                              identities_ready);

                const uint32_t bit = (1u << c);
                auto publish_fallback = [&]()
                {
                    cascade.card_depth_tex = math::Vector4u(0);
                    cascade.card_owner_tex = math::Vector4u(0);
                    card_partition_fallback_mask |= bit;
                    if ((card_partition_fallback_logged_mask & bit) == 0u)
                    {
                        card_partition_fallback_logged_mask |= bit;
                        MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] cascade {} card partition fell back to complete legacy shadow map; owner exclusion inactive",
                                  c);
                    }
                };
                auto publish_unavailable = [&]()
                {
                    cascade.card_depth_tex = math::Vector4u(1u, 0u, 0u, 0u);
                    cascade.card_owner_tex = math::Vector4u(0);
                    card_partition_unavailable_mask |= bit;
                    if ((card_partition_unavailable_logged_mask & bit) == 0u)
                    {
                        card_partition_unavailable_logged_mask |= bit;
                        MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] cascade {} card shadow partition unavailable; failing closed",
                                  c);
                    }
                };

                light_camera->custom_matrices = true;
                light_camera->custom_view = res.light_view_draw;
                light_camera->custom_projection = res.light_proj;

                auto make_shadow_request = [&](TargetPassRequest &req) -> TargetPassRequest &
                {
                    req = TargetPassRequest{};
                    req.target = rt;
                    req.camera = light_camera.get();
                    req.route = RenderPassRoute::ShadowMap;
                    req.load_depth = false;
                    req.use_scissor = false;
                    req.clear_scissor_depth = false;
                    req.cull_mode = CullMode::Front;
                    req.is_shadow_pass = true;
                    req.shadow_reference_camera = main_camera;
                    req.mobility_filter = mobility_filter;
                    req.pass_name = "pass:shadow_csm";
                    tag_shadow_owner(req, c, 0u);
                    return req;
                };

                auto render_ordinary_update = [&](bool partition_flag, bool full, bool allow_render) -> bool
                {
                    if (!allow_render)
                        return false;
                    if (instance_pipeline)
                        instance_pipeline->SetCardShadowPartitionEnabled(partition_flag);
                    if (full)
                    {
                        TargetPassRequest req;
                        make_shadow_request(req);
                        return context->RenderTo(req);
                    }
                    bool all_ok = true;
                    for (uint32_t r = 0u; r < res.dirty_rect_count; ++r)
                    {
                        const auto &rect = res.dirty_rects[r];
                        TargetPassRequest req;
                        make_shadow_request(req);
                        req.load_depth = true;
                        req.use_scissor = true;
                        req.scissor.offset = { static_cast<int32_t>(rect.x), static_cast<int32_t>(rect.y) };
                        req.scissor.extent = { rect.width, rect.height };
                        req.clear_scissor_depth = true;
                        if (!context->RenderTo(req))
                            all_ok = false;
                    }
                    return all_ok;
                };

                auto render_full_shadow = [&](bool partition_flag, bool allow_render) -> bool
                {
                    return render_ordinary_update(partition_flag, true, allow_render);
                };

                bool targets_ready = false;
                scene::render::CardShadowLayerTargets *targets = &card_layer_targets[c];
                if (has_casters && resources_ready && identities_ready)
                {
                    if (EnsureCardShadowLayerTargets())
                    {
                        const VkExtent2D extent = rt->GetExtent();
                        targets_ready = targets->IsValid()
                            && targets->GetWidth() == extent.width
                            && targets->GetHeight() == extent.height
                            && targets->GetOwnerHandle(1u) != 0u
                            && targets->GetOwnerHandle(2u) != 0u
                            && targets->GetDepthHandle(1u) != 0u
                            && targets->GetDepthHandle(2u) != 0u;
                        if (targets_ready)
                        {
                            for (uint32_t layer = 1u; layer <= 2u; ++layer)
                            {
                                ::hgl::render::vulkan::IRenderTarget *layer_rt = targets->GetTarget(layer);
                                ::hgl::render::vulkan::Texture2D *owner = layer_rt ? layer_rt->GetColorTexture(0) : nullptr;
                                ::hgl::render::vulkan::Texture2D *depth = layer_rt ? layer_rt->GetDepthTexture() : nullptr;
                                if (!layer_rt || !owner || !depth
                                 || owner->GetFormat() != VK_FORMAT_R32G32B32A32_SFLOAT
                                 || depth->GetFormat() != VK_FORMAT_D32_SFLOAT
                                 || owner->GetWidth() != extent.width || owner->GetHeight() != extent.height
                                 || depth->GetWidth() != extent.width || depth->GetHeight() != extent.height)
                                {
                                    targets_ready = false;
                                    break;
                                }
                            }
                        }
                    }
                    if (!targets_ready)
                        MLogErrorF(ECSRenderSystems,"[MainLightShadowSystem] cascade {} card targets incomplete; partition cannot publish", c);
                }

                if (has_casters && resources_ready && identities_ready && targets_ready)
                {
                    bool ordinary_ok = render_ordinary_update(true, full_update, true);
                    bool layers_ok = ordinary_ok;
                    if (layers_ok)
                    {
                        instance_pipeline->SetCardShadowLayerInputOwner(
                            targets->GetOwnerHandle(1u), targets->GetOwnerTexture(1u));
                        auto render_card_layer = [&](uint32_t layer) -> bool
                        {
                            if ((forced_card_partition_failure_mask & (1u << (layer - 1u))) != 0u)
                                return false;
                            auto make_card_request = [&](TargetPassRequest &req) -> TargetPassRequest &
                            {
                                req = TargetPassRequest{};
                                req.target = targets->GetTarget(layer);
                                req.camera = light_camera.get();
                                req.load_color = false;
                                req.load_depth = false;
                                req.use_scissor = false;
                                req.clear_scissor_depth = false;
                                req.clear_scissor_color = false;
                                req.cull_mode = CullMode::None;
                                req.route = (layer == 1u)
                                    ? RenderPassRoute::CardShadowLayer1
                                    : RenderPassRoute::CardShadowLayer2;
                                req.shadow_reference_camera = main_camera;
                                req.mobility_filter = mobility_filter;
                                req.pass_name = (layer == 1u)
                                    ? "pass:shadow_card_layer1"
                                    : "pass:shadow_card_layer2";
                                tag_shadow_owner(req, c, layer);
                                return req;
                            };
                            if (full_update)
                            {
                                ++card_layer_pass_count;
                                TargetPassRequest req;
                                make_card_request(req);
                                return context->RenderTo(req);
                            }
                            bool all_ok = true;
                            for (uint32_t r = 0u; r < res.dirty_rect_count; ++r)
                            {
                                const auto &rect = res.dirty_rects[r];
                                ++card_layer_pass_count;
                                TargetPassRequest req;
                                make_card_request(req);
                                req.load_color = true;
                                req.load_depth = true;
                                req.use_scissor = true;
                                req.scissor.offset = { static_cast<int32_t>(rect.x), static_cast<int32_t>(rect.y) };
                                req.scissor.extent = { rect.width, rect.height };
                                req.clear_scissor_depth = true;
                                req.clear_scissor_color = true;
                                if (!context->RenderTo(req))
                                    all_ok = false;
                            }
                            return all_ok;
                        };
                        layers_ok = render_card_layer(1u) && render_card_layer(2u);
                    }

                    if (layers_ok)
                    {
                        const uint32_t card_depth1 = targets->GetDepthHandle(1u);
                        const uint32_t card_depth2 = targets->GetDepthHandle(2u);
                        const uint32_t card_owner1 = targets->GetOwnerHandle(1u);
                        const uint32_t card_owner2 = targets->GetOwnerHandle(2u);
                        if (card_depth1 != 0u && card_depth2 != 0u
                         && card_owner1 != 0u && card_owner2 != 0u)
                        {
                            cascade.card_depth_tex = math::Vector4u(card_depth1, card_depth2, 0u, 0u);
                            cascade.card_owner_tex = math::Vector4u(card_owner1, card_owner2, 0u, 0u);
                            card_partition_published_mask |= bit;
                            continue;
                        }
                    }

                    // Any partial failure advances/targets are not trustworthy for
                    // future cache hits: invalidate so next frame rebuilds fully.
                    shadow_controller->InvalidateStaticCache();
                    const bool legacy_ok = render_full_shadow(false,
                        (forced_card_partition_failure_mask & 4u) == 0u);
                    if (legacy_ok)
                        publish_fallback();
                    else
                        publish_unavailable();
                    continue;
                }

                if (has_casters && resources_ready && !identities_ready)
                {
                    shadow_controller->InvalidateStaticCache();
                    const bool legacy_ok = render_full_shadow(false,
                        (forced_card_partition_failure_mask & 4u) == 0u);
                    if (legacy_ok)
                        publish_fallback();
                    else
                        publish_unavailable();
                    continue;
                }

                if (has_casters && !resources_ready)
                {
                    render_ordinary_update(true, full_update, true);
                    shadow_controller->InvalidateStaticCache();
                    publish_unavailable();
                    continue;
                }

                if (!render_ordinary_update(true, full_update, true))
                {
                    shadow_controller->InvalidateStaticCache();
                    publish_unavailable();
                }
            }

            if (instance_pipeline)
            {
                instance_pipeline->SetCardShadowPartitionEnabled(true);
                instance_pipeline->SetCardShadowLayerInputOwner(0u, nullptr);
            }
            return;
        }

        for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
        {
            if (!IsCascadeEnabled(c))
                continue; // 该级联被关闭，跳过渲染

            const auto &res = updates[c];
            auto *rt = cascade_rts[c].get();
            if (!rt)
                continue;

            // S6 诊断开关（ULRE_DEBUG.toml 的 channels.shadow = true，默认静默）：逐 pass 打印级联/类型/scissor/写侧平移，
            // 与 [S6-COLLECT] 的"图元数 + 实体 ID 校验和"配对读：同批 caster ⇒ 差异在光栅化侧；
            // 不同批 ⇒ 差异在收集/剔除侧。
            const bool s6_pass_log = ULRE_DEBUG_ON(Shadow);

            if (c == 0 || res.need_full_update)
            {
                TargetPassRequest req;
                req.target = rt;
                req.camera = light_camera.get();
                light_camera->custom_matrices = true;
                // 写侧用 light_view_draw：非零环形偏移时它把内容光栅化到物理贴图坐标系，
                // 与读侧 shader 的 fract(shadow_uv + cache_offset·texel) 对齐（偏移为 0 时
                // 它与 light_view 逐位相同）。
                light_camera->custom_view = res.light_view_draw;
                light_camera->custom_projection = res.light_proj;
                req.load_depth = false;
                req.use_scissor = false;
                req.clear_scissor_depth = false;
                req.cull_mode = CullMode::Front;
                req.is_shadow_pass = true;
                req.shadow_reference_camera = main_camera;
                req.pass_name = "pass:shadow_csm";
                req.mobility_filter = c == 0
                    ? (shadow_controller->GetConfig().c0_dynamic_overlay ? static_cast<int>(Mobility::Movable) : -1)
                    : static_cast<int>(Mobility::Static);
                tag_shadow_owner(req, c, 0u);

                context->RenderTo(req);

                if (s6_pass_log)
                    MLogInfoF(ECSRenderSystems,"[S6-PASS] cascade={} kind=full mobility={} off=({},{}) view_t=({:.4f},{:.4f}) load_depth={}",
                             c, req.mobility_filter, res.cache_offset.x, res.cache_offset.y,
                             res.light_view_draw[3][0], res.light_view_draw[3][1],
                             req.load_depth ? 1 : 0);
            }
            else if (res.dirty_rect_count > 0)
            {
                for (uint32_t r = 0; r < res.dirty_rect_count; ++r)
                {
                    const auto &rect = res.dirty_rects[r];
                    TargetPassRequest req;
                    req.target = rt;
                    req.camera = light_camera.get();
                    light_camera->custom_matrices = true;
                    // 局部条带重画：dirty_rects 已是**物理**坐标（含环形接缝拆分），
                    // 用写侧矩阵落在同一坐标系；load_depth=true 保留其余缓存内容。
                    light_camera->custom_view = res.light_view_draw;
                    light_camera->custom_projection = res.light_proj;
                    req.load_depth = true;
                    req.use_scissor = true;
                    req.scissor.offset = { static_cast<int32_t>(rect.x), static_cast<int32_t>(rect.y) };
                    req.scissor.extent = { rect.width, rect.height };
                    req.clear_scissor_depth = true;
                    req.cull_mode = CullMode::Front;
                    req.is_shadow_pass = true;
                    req.shadow_reference_camera = main_camera;
                    req.pass_name = "pass:shadow_csm";
                    req.mobility_filter = static_cast<int>(Mobility::Static);
                    tag_shadow_owner(req, c, 0u);

                    context->RenderTo(req);

                    if (s6_pass_log)
                        MLogInfoF(ECSRenderSystems,"[S6-PASS] cascade={} kind=strip mobility={} off=({},{}) view_t=({:.4f},{:.4f}) rect=({},{},{},{}) load_depth={}",
                                 c, req.mobility_filter, res.cache_offset.x, res.cache_offset.y,
                                 res.light_view_draw[3][0], res.light_view_draw[3][1],
                                 rect.x, rect.y, rect.width, rect.height,
                                 req.load_depth ? 1 : 0);
                }
            }
        }
        if (profile_runtime)
        {
            uint64 active_cascades = 0;
            for (uint32_t c = 0; c < scene::kMaxShadowCascades; ++c)
            {
                if (IsCascadeEnabled(c))
                    ++active_cascades;
            }
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkInstances,
                                           shadow_cascade_count, reinterpret_cast<uint64_t>(this));
            profile_runtime->RecordCounter(profile::RenderProfileMetric::WorkItems,
                                           active_cascades, reinterpret_cast<uint64_t>(this));
        }
    }
}//namespace hgl::ecs
