#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/support/instance/InstanceRenderSystem.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    InstanceBuildSystem::InstanceBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
    }

    RenderPipelineBase *InstanceBuildSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(InstanceRenderPipeline::kName) : nullptr;
    }

    void InstanceBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        if (pipeline)
            pipeline->RunBuild();
    }

    InstanceRenderSystem::InstanceRenderSystem(const AnsiString &name)
        : RenderPipelineDrawSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
    }

    RenderPipelineBase *InstanceRenderSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(InstanceRenderPipeline::kName) : nullptr;
    }

    void InstanceRenderSystem::OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if (pipeline && cmd)
            pipeline->RenderChecked(cmd);
    }
}//namespace hgl::ecs
