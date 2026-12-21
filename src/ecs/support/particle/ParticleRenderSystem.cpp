#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/support/particle/ParticleRenderSystem.h>
#include<hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include<hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    ParticleBuildSystem::ParticleBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
        SetRenderElementType("Particle");
    }

    RenderPipelineBase *ParticleBuildSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(ParticleRenderPipeline::kName) : nullptr;
    }

    void ParticleBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        if(pipeline)
            pipeline->RunBuild();
    }

    ParticleRenderSystem::ParticleRenderSystem(const AnsiString &name)
        : RenderPipelineDrawSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
        SetRenderElementType("Particle");
    }

    RenderPipelineBase *ParticleRenderSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(ParticleRenderPipeline::kName) : nullptr;
    }

    void ParticleRenderSystem::OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if(pipeline && cmd)
            pipeline->Render(cmd);
    }
}
