#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
    class SplineMeshBuildSystem : public BuildSystem
    {
    public:
        explicit SplineMeshBuildSystem(const AnsiString &name = "SplineMeshBuildSystem");
        ~SplineMeshBuildSystem() override = default;

        RenderPipelineBase *GetPipeline(ECSContext *context) override;

    private:
        void OnBuild(RenderPipelineBase *pipeline) override;
    };

    class SplineMeshRenderSystem : public RenderPipelineDrawSystem
    {
    public:
        explicit SplineMeshRenderSystem(const AnsiString &name = "SplineMeshRenderSystem");
        ~SplineMeshRenderSystem() override = default;

        RenderPipelineBase *GetPipeline(ECSContext *context) override;

    private:
        void OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd) override;
    };
}
