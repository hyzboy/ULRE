#include <hgl/ecs/core/DefaultSystems.h>
#include<hgl/common/RenderOptions.h>   // 编译期开关台帐（§2 校验面）
#include <memory>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/system/SystemGroup.h>
#include <hgl/ecs/systems/tick/InputSystem.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/systems/tick/LineBoundsUpdateSystem.h>
#include <hgl/ecs/systems/tick/Transform2DSystem.h>
#include <hgl/ecs/support/hierarchy2d/CullAndSort2DSystem.h>
#include <hgl/ecs/support/hierarchy2d/Sprite2DSyncSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/support/line/LineCollectSystem.h>
#include <hgl/ecs/support/line/LineBuildSystem.h>
#include <hgl/ecs/support/line/LineRenderSystem.h>
#include <hgl/ecs/systems/tick/SimpleLineBoundsUpdateSystem.h>
#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/ecs/support/line/SimpleLineCollectSystem.h>
#include <hgl/ecs/support/line/SimpleLineBuildSystem.h>
#include <hgl/ecs/support/line/SimpleLineRenderSystem.h>
#include <hgl/ecs/support/line/DebugLineShapeManager.h>
#include <hgl/ecs/support/line/DebugLineShapeSystems.h>
#include <hgl/ecs/support/curve/SceneCurveManager.h>
#include <hgl/ecs/support/curve/SceneCurveSystems.h>
#include <hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include <hgl/ecs/support/spline/SplineMeshRenderSystem.h>
#include <hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include <hgl/ecs/support/instance/InstanceRenderSystem.h>
#include <hgl/ecs/support/instance/ModelBatchSystem.h>
#include <hgl/ecs/support/impostor/ImpostorComponentSystem.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderSystem.h>
#include <hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include <hgl/ecs/support/particle/ParticleRenderSystem.h>
#include <hgl/type/Smart.h>
#include <hgl/ecs/systems/render/collect/SimpleLineStatsSystem.h>
#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/ecs/support/text/TextCollectSystem.h>
#include <hgl/ecs/support/text/TextBuildSystem.h>
#include <hgl/ecs/support/text/TextSyncSystem.h>
#include <hgl/ecs/support/text/TextRenderSystem.h>
#include <hgl/ecs/support/text/TextOverlayRenderSystem.h>
#include <hgl/ecs/systems/render/collect/LineStatsSystem.h>
#include <hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/ecs/systems/render/light_shadow/ColorPaletteSystem.h>
#include <hgl/ecs/systems/render/frame/RenderTargetSystem.h>
#include <hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/ecs/support/primitive/PrimitiveCullSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveSortSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveBuildSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveOverlayRenderSystem.h>
#include <hgl/ecs/support/primitive/PrimitiveUI2DRenderSystem.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#include <hgl/ecs/support/cull/CPUCullReferenceSystem.h>
#if ULRE_ENABLE_PROFILING
#include <hgl/ecs/support/debug/ProfOverlaySystem.h>
#endif
#if ULRE_ENABLE_DEBUG_VIEW
#include <hgl/ecs/support/debug/ViewModeSystem.h>
#endif
#include <hgl/ecs/systems/render/buffer/RenderBufferUploadSystem.h>
#include <hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include <hgl/ecs/systems/render/streaming/GeometryStreamingSystem.h>
#include <hgl/ecs/systems/render/streaming/ModelStreamingSystem.h>
#include <hgl/ecs/systems/render/frame/SwapchainNextImageSystem.h>
#include <hgl/ecs/systems/render/frame/SwapchainSubmitSystem.h>
#include <hgl/ecs/systems/render/buffer/ViewUBOCommitSystem.h>
#include <hgl/ecs/systems/render/buffer/RenderSceneUBOSystem.h>
#include <hgl/scene/render/RenderContext.h>
#include <hgl/render/vulkan/VKRenderTarget.h>

namespace
{
    /// 幂等注册：已有就取回，没有才注册。tick / render 由系统自身相位决定，故不再分两个包装。
    template<typename T>
    std::shared_ptr<T> EnsureSystem(hgl::ecs::ECSContext* ctx)
    {
        if (!ctx)
            return nullptr;

        auto system = ctx->GetSystem<T>();
        if (!system)
            system = ctx->RegisterSystem<T>();

        return system;
    }

    bool InstallPrimitiveGroup(hgl::ecs::ECSContext* ctx, hgl::render::vulkan::IRenderTarget* /*default_rt*/)
    {
        if (!ctx)
            return false;

        auto *device = ctx->Environment().GetGPUDevice();

        // Normalize geometry entities and collect model template Shading Groups.
        auto render_collect_system = EnsureSystem<hgl::ecs::RenderCollectSystem>(ctx);
        if (render_collect_system)
        {
            render_collect_system->SetWorld(ctx);
        }

        // Buffer upload is a shared utility system, not Primitive-specific
        auto render_upload_system = EnsureSystem<hgl::ecs::RenderBufferUploadSystem>(ctx);
        if (render_upload_system)
        {
            render_upload_system->SetWorld(ctx);
            render_upload_system->SetDevice(device);
        }

        // 纹理流式加载：把材质里"只给了文件名"的纹理句柄在后台读盘 + 上传，
        // 就绪后 CanRender 会自动放行。相位 RenderPreBeginFrame，早于引擎的
        // UpdateUploadQueue，所以本帧发起、下帧生效。
        EnsureSystem<hgl::ecs::TextureStreamingSystem>(ctx);

        // 几何流式加载：把图元资产里"只给了路径"的几何句柄在后台读盘 + 主线程建 buffer。
        // 与纹理流送共用同一台 LoadedFileManager（设备级串行读盘），相位相同；
        // 就绪前 CanRender 的几何门禁会拦住图元。
        EnsureSystem<hgl::ecs::GeometryStreamingSystem>(ctx);

        // 场景流式加载：把一个 .model 包推成「图元 + 节点树」。它管的是
        // 「读包 → 建计划单 → 解析产物 → 等图元几何就绪」这一段，子项几何与纹理
        // 仍由上面两个流送系统各自负责（本系统只查真值、不重复派发）。
        EnsureSystem<hgl::ecs::ModelStreamingSystem>(ctx);

        // Register the Primitive pipeline and its thin proxy systems directly
        // (the RenderPipelineGroup container abstraction was removed — it had
        // devolved into a one-shot installer; Context stays element-agnostic
        // via this installer mechanism instead)
        auto pipeline = std::make_unique<hgl::ecs::PrimitiveRenderPipeline>(ctx);
        ctx->PipelineRegistry().Register("Primitive", pipeline.release());
        ctx->RegisterSystem<hgl::ecs::PrimitiveCullSystem>();
        ctx->RegisterSystem<hgl::ecs::PrimitiveSortSystem>();
        ctx->RegisterSystem<hgl::ecs::PrimitiveBuildSystem>();
        ctx->RegisterSystem<hgl::ecs::PrimitiveRenderSystem>();
        ctx->RegisterSystem<hgl::ecs::PrimitiveOverlayRenderSystem>();
        ctx->RegisterSystem<hgl::ecs::PrimitiveUI2DRenderSystem>();

        // GPU cull system for entity-based frustum culling (T3d-1b)
        auto gpu_cull_system = EnsureSystem<hgl::ecs::GPUCullSystem>(ctx);
        if (gpu_cull_system)
        {
            gpu_cull_system->Initialize(ctx);
            // A6-d T2：接管已强制（opt-in 面整体删除）——dispatch 与 gather 接管恒开；
            // 实际是否接管某批仍由 RenderBatchPipeline 的逐批 guard 判定。
        }

#if ULRE_ENABLE_CPU_CULL_PARITY_TEST
        // CPU cull reference system for parity testing (T3d-2) - 仅在显式开启对拍测试时注册，避免生产管线每 60 帧 GPU stall
        auto cpu_cull_system = EnsureSystem<hgl::ecs::CPUCullReferenceSystem>(ctx);
        if (cpu_cull_system)
        {
            cpu_cull_system->Initialize(ctx);
        }
#endif

        // T3f-2：GPU 剔除结果接管绘制改由 `RenderBatchPipeline::TryApplyGPUCullOverride`
        // （FinalizeBatches 开头、批建成之后逐帧 guard）+ `GPUCullSystem::ApplyGPUCullOverrideHook`
        // 承担——原 `GPUCullResultHookSystem`（RenderFrameSync 阶段"挂第一个批、清其余批"）
        // 的接线方式与批生命周期不匹配（跨帧批对象、items 清零丢绘制），随本批删除。

        return true;
    }

    bool InstallTextGroup(hgl::ecs::ECSContext* ctx, hgl::render::vulkan::IRenderTarget* /*default_rt*/)
    {
        if (!ctx)
            return false;

        // Register the Text pipeline (direct RenderPipelineBase derived) and its
        // thin proxy systems directly
        auto text_pipeline = std::make_unique<hgl::ecs::TextRenderPipeline>();
        text_pipeline->SetWorld(ctx);
        text_pipeline->SetRenderContext(ctx->Environment().GetRenderContext());
        ctx->PipelineRegistry().Register("Text", text_pipeline.release());
        ctx->RegisterSystem<hgl::ecs::TextCollectSystem>();
        ctx->RegisterSystem<hgl::ecs::TextBuildSystem>();
        ctx->RegisterSystem<hgl::ecs::TextSyncSystem>();
        ctx->RegisterSystem<hgl::ecs::TextRenderSystem>();
        ctx->RegisterSystem<hgl::ecs::TextOverlayRenderSystem>();

        return true;
    }


    bool InstallLineGroup(hgl::ecs::ECSContext* ctx, hgl::render::vulkan::IRenderTarget* /*default_rt*/)
    {
        if (!ctx)
            return false;

        // LineBoundsUpdateSystem is a tick system, stays outside the group
        auto line_bounds_update_system = EnsureSystem<hgl::ecs::LineBoundsUpdateSystem>(ctx);
        if (line_bounds_update_system)
            line_bounds_update_system->SetWorld(ctx);

        // Register the Line pipeline and its thin proxy systems directly
        auto line_pipeline = std::make_unique<hgl::ecs::LineRenderPipeline>(ctx);
        ctx->PipelineRegistry().Register("Line", line_pipeline.release());
        ctx->RegisterSystem<hgl::ecs::LineCollectSystem>();
        ctx->RegisterSystem<hgl::ecs::LineBuildSystem>();
        ctx->RegisterSystem<hgl::ecs::LineRenderSystem>();

#if ULRE_ECS_DEBUG_API
        // Stats system (thin stats logger, 按需注册；开关见 RenderOptions.h §2)
        EnsureSystem<hgl::ecs::LineStatsSystem>(ctx);
#endif

        // ── SimpleLine：标准 Vulkan 原生 1px 线（mesh shader layout(lines) 发射）──
        // 与 Line 组共开关（组件表 group = Line，元素类型同为 "Line"）
        auto simple_line_bounds_update_system = EnsureSystem<hgl::ecs::SimpleLineBoundsUpdateSystem>(ctx);
        if (simple_line_bounds_update_system)
            simple_line_bounds_update_system->SetWorld(ctx);

        auto simple_line_pipeline = std::make_unique<hgl::ecs::SimpleLineRenderPipeline>(ctx);
        ctx->PipelineRegistry().Register(hgl::ecs::SimpleLineRenderPipeline::kName, simple_line_pipeline.release());
        ctx->RegisterSystem<hgl::ecs::SimpleLineCollectSystem>();
        ctx->RegisterSystem<hgl::ecs::SimpleLineBuildSystem>();
        ctx->RegisterSystem<hgl::ecs::SimpleLineRenderSystem>();

#if ULRE_ECS_DEBUG_API
        EnsureSystem<hgl::ecs::SimpleLineStatsSystem>(ctx);
#endif

        return true;
    }

    bool InstallHierarchy2DGroup(hgl::ecs::ECSContext* ctx, hgl::render::vulkan::IRenderTarget* /*default_rt*/)
    {
        if (!ctx)
            return false;

        // 2D 层级求值器（tick 相位）：挂载 Transform2D/Layer2D 即懒装
        auto transform_2d_system = EnsureSystem<hgl::ecs::Transform2DSystem>(ctx);
        if (transform_2d_system)
            transform_2d_system->SetWorld(ctx);

        // 剔除 + 排序表（RenderBatch 相位，依赖上者）
        auto cull_sort_2d = EnsureSystem<hgl::ecs::CullAndSort2DSystem>(ctx);
        if (cull_sort_2d)
            cull_sort_2d->SetWorld(ctx);

        // 精灵桥：Sprite2DComponent → 场景管线 UnlitTexture 单位矩形（TickPostCamera）
        auto sprite_sync = EnsureSystem<hgl::ecs::Sprite2DSyncSystem>(ctx);
        if (sprite_sync)
            sprite_sync->SetWorld(ctx);

        return true;
    }

    void RegisterBuiltinSystemGroupInstallers()
    {
        static bool registered = false;
        if (registered)
            return;

        auto& registry = hgl::ecs::SystemGroupRegistry::Get();
        // A2：组名统一取自 kSystemGroupNames（唯一一份字符串），不再就地写字面量
        registry.RegisterGroupInstaller(hgl::ecs::kSystemGroupNames[static_cast<uint32_t>(hgl::ecs::SystemGroupID::Primitive)], InstallPrimitiveGroup);
        registry.RegisterGroupInstaller(hgl::ecs::kSystemGroupNames[static_cast<uint32_t>(hgl::ecs::SystemGroupID::Text)],      InstallTextGroup);
        registry.RegisterGroupInstaller(hgl::ecs::kSystemGroupNames[static_cast<uint32_t>(hgl::ecs::SystemGroupID::Line)],      InstallLineGroup);
        registry.RegisterGroupInstaller(hgl::ecs::kSystemGroupNames[static_cast<uint32_t>(hgl::ecs::SystemGroupID::Hierarchy2D)], InstallHierarchy2DGroup);

        registered = true;
    }
}

namespace hgl::ecs
{
    void EnsureCoreEcsSystems(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget *default_rt)
    {
        if (!ctx)
            return;

        RegisterBuiltinSystemGroupInstallers();

        auto *rc = ctx->Environment().GetRenderContext();

        EnsureSystem<ecs::InputSystem>(ctx);
        auto camera_system = EnsureSystem<ecs::CameraSystem>(ctx);
        EnsureSystem<ecs::LightSystem>(ctx);
        auto environment_system = EnsureSystem<ecs::EnvironmentSystem>(ctx);
        EnsureSystem<ecs::MainLightShadowSystem>(ctx);
        auto color_palette_system = EnsureSystem<ecs::ColorPaletteSystem>(ctx);
        auto render_target_system = EnsureSystem<ecs::RenderTargetSystem>(ctx);
        EnsureSystem<ecs::SwapchainNextImageSystem>(ctx);
        EnsureSystem<ecs::SwapchainSubmitSystem>(ctx);
        EnsureSystem<ecs::RenderSceneUBOSystem>(ctx);
        EnsureSystem<ecs::ViewUBOCommitSystem>(ctx);
#if ULRE_ENABLE_PROFILING
        if (auto overlay = EnsureSystem<ecs::ProfOverlaySystem>(ctx))
            overlay->SetProfileFrameStore(&ctx->Runner().GetProfileFrameStore());
#endif
#if ULRE_ENABLE_DEBUG_VIEW
        EnsureSystem<ecs::ViewModeSystem>(ctx);
#endif

        if (environment_system)
            environment_system->SetRenderContext(rc);

        if (color_palette_system)
            color_palette_system->SetRenderContext(rc);

        if (camera_system)
        {
            camera_system->SetRenderContext(rc);
            camera_system->SetViewportInfo(default_rt ? default_rt->GetViewportInfo() : nullptr);
        }

        if (render_target_system)
        {
            render_target_system->SetRenderContext(rc);
            render_target_system->SetRenderTarget(default_rt ? default_rt : ctx->Environment().GetRenderTarget());
        }

        // 通用 GPU 批量实例管线：与内置渲染组共存；无批次时零开销。
        if (!ctx->PipelineRegistry().Get(ecs::InstanceRenderPipeline::kName))
        {
            AutoDelete<ecs::InstanceRenderPipeline> pipeline(new ecs::InstanceRenderPipeline(ctx));
            ctx->PipelineRegistry().Register(ecs::InstanceRenderPipeline::kName, pipeline.Finish());
        }
        EnsureSystem<ecs::ModelBatchBuildSystem>(ctx);
        EnsureSystem<ecs::ImpostorComponentBuildSystem>(ctx);
        EnsureSystem<ecs::InstanceBuildSystem>(ctx);
        EnsureSystem<ecs::InstanceRenderSystem>(ctx);

        // 独立动态网格最小路径：只有显式发布动态网格时才分配 GPU 资源。
        if (!ctx->PipelineRegistry().Get(ecs::DynamicMeshRenderPipeline::kName))
        {
            AutoDelete<ecs::DynamicMeshRenderPipeline> pipeline(new ecs::DynamicMeshRenderPipeline(ctx));
            ctx->PipelineRegistry().Register(ecs::DynamicMeshRenderPipeline::kName, pipeline.Finish());
        }
        EnsureSystem<ecs::DynamicMeshBuildSystem>(ctx);
        EnsureSystem<ecs::DynamicMeshRenderSystem>(ctx);

        // GPU 粒子直连最小路径：未 BindSimulation 时不创建材质/PSO。
        if (!ctx->PipelineRegistry().Get(ecs::ParticleRenderPipeline::kName))
        {
            AutoDelete<ecs::ParticleRenderPipeline> pipeline(new ecs::ParticleRenderPipeline(ctx));
            ctx->PipelineRegistry().Register(ecs::ParticleRenderPipeline::kName, pipeline.Finish());
        }
        EnsureSystem<ecs::ParticleBuildSystem>(ctx);
        EnsureSystem<ecs::ParticleRenderSystem>(ctx);

        // Debug/Editor 专用线框形状：无 Entity/Component，世界级管理器 + 两薄代理系统；
        // 不设 RenderElementType（不挂组件驱动组，始终启用），空集零 GPU 初始化。
        if (!ctx->PipelineRegistry().Get(ecs::DebugLineShapeManager::kName))
        {
            AutoDelete<ecs::DebugLineShapeManager> pipeline(new ecs::DebugLineShapeManager(ctx));
            ctx->PipelineRegistry().Register(ecs::DebugLineShapeManager::kName, pipeline.Finish());
        }
        EnsureSystem<ecs::DebugLineShapeBuildSystem>(ctx);
        EnsureSystem<ecs::DebugLineShapeRenderSystem>(ctx);

        // 场景可编辑折线/曲线：CPU CurveDocument + 独立 LineList 预览管理器；同样无 Entity/Component、空集零 GPU。
        if (!ctx->PipelineRegistry().Get(ecs::SceneCurveManager::kName))
        {
            AutoDelete<ecs::SceneCurveManager> pipeline(new ecs::SceneCurveManager(ctx));
            ctx->PipelineRegistry().Register(ecs::SceneCurveManager::kName, pipeline.Finish());
        }
        EnsureSystem<ecs::SceneCurveBuildSystem>(ctx);
        EnsureSystem<ecs::SceneCurveRenderSystem>(ctx);

        // 实时变形 SplineMesh / InstancedSplineMesh：源几何只上传一次，分段帧走 BufferRangePool。
        if (!ctx->PipelineRegistry().Get(ecs::SplineMeshRenderPipeline::kName))
        {
            AutoDelete<ecs::SplineMeshRenderPipeline> pipeline(new ecs::SplineMeshRenderPipeline(ctx));
            ctx->PipelineRegistry().Register(ecs::SplineMeshRenderPipeline::kName, pipeline.Finish());
        }
        EnsureSystem<ecs::SplineMeshBuildSystem>(ctx);
        EnsureSystem<ecs::SplineMeshRenderSystem>(ctx);
    }

    bool EnsureSystemGroupSystems(ECSContext *ctx, SystemGroupID group, ::hgl::render::vulkan::IRenderTarget *default_rt)
    {
        if (!ctx || group == SystemGroupID::None)
            return false;

        EnsureCoreEcsSystems(ctx, default_rt);

        if (ctx->GetSystemRegistry().IsSystemGroupInstalled(group))
            return true;

        auto& registry = SystemGroupRegistry::Get();
        const bool installed = registry.EnsureGroupSystems(
            kSystemGroupNames[static_cast<uint32_t>(group)], ctx, default_rt);
        if (!installed)
            return false;

        ctx->GetSystemRegistry().MarkSystemGroupInstalled(group);
        return true;
    }

    DefaultEcsSystems RegisterDefaultEcsSystems(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget *default_rt)
    {
        DefaultEcsSystems systems;
        if (!ctx)
            return systems;

        EnsureCoreEcsSystems(ctx, default_rt);
        EnsureSystemGroupSystems(ctx, SystemGroupID::Primitive, default_rt);
        EnsureSystemGroupSystems(ctx, SystemGroupID::Text, default_rt);
        EnsureSystemGroupSystems(ctx, SystemGroupID::Line, default_rt);

        // Prime group metadata once so graph construction never rescans
        hgl::ecs::EnsureSystemGroupsRegistered(ctx);

        systems.input_system = ctx->GetSystem<ecs::InputSystem>();

        return systems;
    }
}
