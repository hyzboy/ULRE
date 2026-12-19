#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
    /// Stages CPU-authoritative model batch matrices (or exposes borrowed
    /// GPU-authoritative matrix buffers) for GPU template expansion.
    class ModelBatchBuildSystem final : public BuildSystem
    {
    public:
        explicit ModelBatchBuildSystem(const AnsiString &name = "ModelBatchBuildSystem");
    private:
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
        void OnBuild(RenderPipelineBase *pipeline) override;
    };
}
