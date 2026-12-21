#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderSystem.h>
#include<hgl/ecs/support/dynamic/DynamicMeshRenderPipeline.h>
#include<hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    DynamicMeshBuildSystem::DynamicMeshBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
        SetRenderElementType("DynamicMesh");
    }

    RenderPipelineBase *DynamicMeshBuildSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName) : nullptr;
    }

    void DynamicMeshBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        if(pipeline)
            pipeline->RunBuild();
    }

    DynamicMeshRenderSystem::DynamicMeshRenderSystem(const AnsiString &name)
        : RenderPipelineDrawSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
        SetRenderElementType("DynamicMesh");
    }

    RenderPipelineBase *DynamicMeshRenderSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(DynamicMeshRenderPipeline::kName) : nullptr;
    }

    void DynamicMeshRenderSystem::OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if(pipeline && cmd)
            pipeline->Render(cmd);
    }
}
