#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
    class DynamicMeshBuildSystem final : public BuildSystem
    {
    public:
        explicit DynamicMeshBuildSystem(const AnsiString &name = "DynamicMeshBuildSystem");
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
    private:
        void OnBuild(RenderPipelineBase *pipeline) override;
    };

    class DynamicMeshRenderSystem final : public RenderPipelineDrawSystem
    {
    public:
        explicit DynamicMeshRenderSystem(const AnsiString &name = "DynamicMeshRenderSystem");
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
    private:
        void OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd) override;
    };
}
