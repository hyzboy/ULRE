#include <hgl/ecs/support/particle/ParticleRenderSystem.h>
#include <hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/type/Smart.h>

namespace
{
    template<typename T>
    std::shared_ptr<T> EnsureParticleSystem(hgl::ecs::ECSContext *ctx)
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
    bool InstallParticleGroup(ECSContext *ctx, ::hgl::render::vulkan::IRenderTarget *)
    {
        if (!ctx)
            return false;

        // 粒子组按需安装，不隐式强开 Primitive/几何流送等其它系统组。
        if (!ctx->PipelineRegistry().Get(ParticleRenderPipeline::kName))
        {
            AutoDelete<ParticleRenderPipeline> pipeline(new ParticleRenderPipeline(ctx));
            if (!pipeline)
                return false;
            ctx->PipelineRegistry().Register(ParticleRenderPipeline::kName, pipeline.Finish());
        }

        EnsureParticleSystem<ParticleSimulationSystem>(ctx);
        EnsureParticleSystem<ParticleBuildSystem>(ctx);
        EnsureParticleSystem<ParticleRenderSystem>(ctx);
        return true;
    }
}
