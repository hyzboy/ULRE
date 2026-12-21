#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/line/DebugLineShapeSystems.h>
#include <hgl/ecs/support/line/DebugLineShapeManager.h>
#include <hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    DebugLineShapeBuildSystem::DebugLineShapeBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
        // 不设置 RenderElementType：不挂组件驱动系统组，始终启用。
    }

    RenderPipelineBase *DebugLineShapeBuildSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(DebugLineShapeManager::kName) : nullptr;
    }

    void DebugLineShapeBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        if (pipeline)
            pipeline->RunBuild();
    }

    DebugLineShapeRenderSystem::DebugLineShapeRenderSystem(const AnsiString &name)
        : RenderPipelineDrawSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
        // 不设置 RenderElementType：不挂组件驱动系统组，始终启用。
    }

    RenderPipelineBase *DebugLineShapeRenderSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(DebugLineShapeManager::kName) : nullptr;
    }

    void DebugLineShapeRenderSystem::OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if (pipeline && cmd)
            pipeline->Render(cmd);
    }
}//namespace hgl::ecs
