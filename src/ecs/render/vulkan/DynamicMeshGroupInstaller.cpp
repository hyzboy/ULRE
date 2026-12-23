#include <hgl/ecs/render/vulkan/DynamicMeshGroupInstaller.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include <hgl/ecs/support/dynamic/DynamicMeshRenderSystem.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/type/Smart.h>

namespace
{
    template<typename T>
    std::shared_ptr<T> EnsureDynamicMeshSystem(hgl::ecs::ECSContext *ctx)
    {
        auto system = ctx->GetSystem<T>();
        if (!system)
            system = ctx->RegisterSystem<T>();
        return system;
    }
}

namespace hgl::ecs
{
    bool InstallDynamicMeshGroup(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget *)
    {
        if (!ctx)
            return false;

        if (!ctx->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName))
        {
            AutoDelete<DynamicMeshRenderPipeline> pipeline(new DynamicMeshRenderPipeline(ctx));
            if (!pipeline)
                return false;
            ctx->PipelineRegistry().Register(DynamicMeshRenderPipeline::kName, pipeline.Finish());
        }

        const auto build = EnsureDynamicMeshSystem<DynamicMeshBuildSystem>(ctx);
        const auto draw = EnsureDynamicMeshSystem<DynamicMeshRenderSystem>(ctx);
        return build && draw;
    }
}
