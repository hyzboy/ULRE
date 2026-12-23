#include <hgl/ecs/render/vulkan/SplineMeshGroupInstaller.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include <hgl/ecs/support/spline/SplineMeshRenderSystem.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/type/Smart.h>

namespace
{
    template<typename T>
    std::shared_ptr<T> EnsureSplineSystem(hgl::ecs::ECSContext *ctx)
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
    bool InstallSplineMeshGroup(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget * /*default_rt*/)
    {
        if (!ctx)
            return false;

        if (!ctx->PipelineRegistry().Get(SplineMeshRenderPipeline::kName))
        {
            AutoDelete<SplineMeshRenderPipeline> pipeline(new SplineMeshRenderPipeline(ctx));
            if (!pipeline)
                return false;
            ctx->PipelineRegistry().Register(SplineMeshRenderPipeline::kName, pipeline.Finish());
        }

        auto bake = EnsureSplineSystem<SplineMeshBakeSystem>(ctx);
        if (bake)
            bake->SetWorld(ctx);
        EnsureSplineSystem<SplineMeshBuildSystem>(ctx);
        EnsureSplineSystem<SplineMeshRenderSystem>(ctx);
        return true;
    }
}
