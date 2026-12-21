#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
    class InstanceBuildSystem final : public BuildSystem
    {
    public:
        explicit InstanceBuildSystem(const AnsiString &name = "InstanceBuildSystem");
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
    private:
        void OnBuild(RenderPipelineBase *pipeline) override;
    };

    class InstanceRenderSystem final : public RenderPipelineDrawSystem
    {
    public:
        explicit InstanceRenderSystem(const AnsiString &name = "InstanceRenderSystem");
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
    private:
        void OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd) override;
    };
}//namespace hgl::ecs
