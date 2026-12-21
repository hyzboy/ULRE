#pragma once

#include <hgl/ecs/support/pipeline/RenderPipelineSystem.h>

namespace hgl::ecs
{
    /// DebugLineShape 的构建薄代理（RenderBatch 相位，调用 manager 的 Build/合并顶点流）。
    /// 不设置 RenderElementType：不挂组件驱动系统组，始终启用；空集由 manager 自行早退。
    class DebugLineShapeBuildSystem : public BuildSystem
    {
    public:
        explicit DebugLineShapeBuildSystem(const AnsiString &name = "DebugLineShapeBuildSystem");
        ~DebugLineShapeBuildSystem() override = default;

        RenderPipelineBase *GetPipeline(ECSContext *context) override;

    private:
        void OnBuild(RenderPipelineBase *pipeline) override;
    };

    /// DebugLineShape 的绘制薄代理（RenderDrawSubmit 相位，绑定 LineList 管线并单次派发）。
    class DebugLineShapeRenderSystem : public RenderPipelineDrawSystem
    {
    public:
        explicit DebugLineShapeRenderSystem(const AnsiString &name = "DebugLineShapeRenderSystem");
        ~DebugLineShapeRenderSystem() override = default;

        RenderPipelineBase *GetPipeline(ECSContext *context) override;

    private:
        void OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd) override;
    };
}//namespace hgl::ecs
