#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::render::vulkan
{
    class IRenderTarget;
}

namespace hgl::ecs
{
    class ECSContext;

    /// 世界 Tick 相位推进正式粒子发射器；只在本世界存在 ParticleEmitter 组件时启用。
    class ParticleSimulationSystem final : public System
    {
    public:
        explicit ParticleSimulationSystem(const AnsiString &name = "ParticleSimulationSystem");
    protected:
        void Update(float delta_time) override;
    };

    bool InstallParticleGroup(ECSContext *ctx, render::vulkan::IRenderTarget *default_rt);

    class ParticleBuildSystem final : public BuildSystem
    {
    public:
        explicit ParticleBuildSystem(const AnsiString &name = "ParticleBuildSystem");
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
    private:
        void OnBuild(RenderPipelineBase *pipeline) override;
    };

    class ParticleRenderSystem final : public RenderPipelineDrawSystem
    {
    public:
        explicit ParticleRenderSystem(const AnsiString &name = "ParticleRenderSystem");
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
    private:
        void OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd) override;
    };
}
