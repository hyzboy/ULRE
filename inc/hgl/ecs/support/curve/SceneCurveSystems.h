#pragma once

#include <hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
    /// SceneCurve 的构建薄代理（RenderBatch，重建脏曲线缓存并合并 LineList 顶点流）。
    /// 不设置 RenderElementType：不挂组件驱动系统组，始终启用；空集由 manager 早退。
    class SceneCurveBuildSystem : public BuildSystem
    {
    public:
        explicit SceneCurveBuildSystem(const AnsiString &name = "SceneCurveBuildSystem");
        ~SceneCurveBuildSystem() override = default;

        RenderPipelineBase *GetPipeline(ECSContext *context) override;

    private:
        void OnBuild(RenderPipelineBase *pipeline) override;
    };

    /// SceneCurve 的绘制薄代理（RenderDrawSubmit，绑定原生 LineList 管线并单次派发）。
    class SceneCurveRenderSystem : public RenderPipelineDrawSystem
    {
    public:
        explicit SceneCurveRenderSystem(const AnsiString &name = "SceneCurveRenderSystem");
        ~SceneCurveRenderSystem() override = default;

        RenderPipelineBase *GetPipeline(ECSContext *context) override;

    private:
        void OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd) override;
    };
}//namespace hgl::ecs
