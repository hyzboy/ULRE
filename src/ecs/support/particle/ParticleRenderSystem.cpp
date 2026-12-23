#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/support/particle/ParticleRenderSystem.h>
#include<hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include<hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    ParticleSimulationSystem::ParticleSimulationSystem(const AnsiString &name)
        : System(name)
    {
        SetExecutionPhase(ExecutionPhase::TickTransform);
        SetRenderElementType("Particle");
    }

    void ParticleSimulationSystem::Update(float delta_time)
    {
        auto *context = dynamic_cast<ECSContext *>(GetCoreContext());
        if(!context)
            return;

        ParticleRenderPipeline *pipeline = dynamic_cast<ParticleRenderPipeline *>(
            context->PipelineRegistry().Get(ParticleRenderPipeline::kName));
        if(pipeline)
            pipeline->AdvanceWorldTick(delta_time);
    }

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
