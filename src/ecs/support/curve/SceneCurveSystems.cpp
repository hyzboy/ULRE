#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/curve/SceneCurveSystems.h>
#include <hgl/ecs/support/curve/SceneCurveManager.h>
#include <hgl/ecs/render/vulkan/Context.h>

namespace hgl::ecs
{
    SceneCurveBuildSystem::SceneCurveBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
    }

    RenderPipelineBase *SceneCurveBuildSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(SceneCurveManager::kName) : nullptr;
    }

    void SceneCurveBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        if (pipeline)
            pipeline->RunBuild();
    }

    SceneCurveRenderSystem::SceneCurveRenderSystem(const AnsiString &name)
        : RenderPipelineDrawSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
    }

    RenderPipelineBase *SceneCurveRenderSystem::GetPipeline(ECSContext *context)
    {
        return context ? context->PipelineRegistry().Get(SceneCurveManager::kName) : nullptr;
    }

    void SceneCurveRenderSystem::OnRender(RenderPipelineBase *pipeline, hgl::render::vulkan::RenderCmdBuffer *cmd)
    {
        if (pipeline && cmd)
            pipeline->Render(cmd);
    }
}//namespace hgl::ecs
