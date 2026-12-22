#include <hgl/ecs/render/vulkan/LineGroupInstaller.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/ecs/systems/tick/LineBoundsUpdateSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/support/line/LineCollectSystem.h>
#include <hgl/ecs/support/line/LineBuildSystem.h>
#include <hgl/ecs/support/line/LineRenderSystem.h>
#include <hgl/ecs/systems/tick/SimpleLineBoundsUpdateSystem.h>
#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/ecs/support/line/SimpleLineCollectSystem.h>
#include <hgl/ecs/support/line/SimpleLineBuildSystem.h>
#include <hgl/ecs/support/line/SimpleLineRenderSystem.h>
#include <hgl/ecs/systems/render/collect/LineStatsSystem.h>
#include <hgl/ecs/systems/render/collect/SimpleLineStatsSystem.h>
#include <hgl/type/Smart.h>

namespace
{
    template<typename T>
    std::shared_ptr<T> EnsureLineSystem(hgl::ecs::ECSContext *ctx)
    {
        if (!ctx)
            return nullptr;

        auto system = ctx->GetSystem<T>();
        if (!system)
            system = ctx->RegisterSystem<T>();

        return system;
    }
}

namespace hgl::ecs
{
    bool InstallLineGroup(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget * /*default_rt*/)
    {
        if (!ctx)
            return false;

        auto line_bounds_update_system = EnsureLineSystem<LineBoundsUpdateSystem>(ctx);
        if (line_bounds_update_system)
            line_bounds_update_system->SetWorld(ctx);

        auto line_pipeline = std::make_unique<LineRenderPipeline>(ctx);
        ctx->PipelineRegistry().Register("Line", line_pipeline.release());
        ctx->RegisterSystem<LineCollectSystem>();
        ctx->RegisterSystem<LineBuildSystem>();
        ctx->RegisterSystem<LineRenderSystem>();

#if ULRE_ECS_DEBUG_API
        EnsureLineSystem<LineStatsSystem>(ctx);
#endif

        auto simple_line_bounds_update_system = EnsureLineSystem<SimpleLineBoundsUpdateSystem>(ctx);
        if (simple_line_bounds_update_system)
            simple_line_bounds_update_system->SetWorld(ctx);

        auto simple_line_pipeline = std::make_unique<SimpleLineRenderPipeline>(ctx);
        ctx->PipelineRegistry().Register(SimpleLineRenderPipeline::kName, simple_line_pipeline.release());
        ctx->RegisterSystem<SimpleLineCollectSystem>();
        ctx->RegisterSystem<SimpleLineBuildSystem>();
        ctx->RegisterSystem<SimpleLineRenderSystem>();

#if ULRE_ECS_DEBUG_API
        EnsureLineSystem<SimpleLineStatsSystem>(ctx);
#endif

        return true;
    }
}
