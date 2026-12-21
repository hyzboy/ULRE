#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/support/spline/SplineMeshRenderSystem.h>
#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    SplineMeshBuildSystem::SplineMeshBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
    }

    RenderPipelineBase *SplineMeshBuildSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(SplineMeshRenderPipeline::kName) : nullptr;
    }

    void SplineMeshBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        if(pipeline)
            pipeline->RunBuild();
    }

    SplineMeshRenderSystem::SplineMeshRenderSystem(const AnsiString &name)
        : RenderPipelineDrawSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
    }

    RenderPipelineBase *SplineMeshRenderSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(SplineMeshRenderPipeline::kName) : nullptr;
    }

    void SplineMeshRenderSystem::OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if(pipeline && cmd)
            pipeline->Render(cmd);
    }
}
