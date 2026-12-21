#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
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
