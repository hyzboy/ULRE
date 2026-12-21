#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/line/LineRenderSystem.h>
#include <hgl/ecs/support/line/LineBuildSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/systems/render/buffer/RenderBufferUploadSystem.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs
{
    LineRenderSystem::LineRenderSystem(const AnsiString& name)
        : RenderPipelineDrawSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderDrawSubmit);
        SetRenderElementType("Line");
    }

    RenderPipelineBase* LineRenderSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get(LineRenderPipeline::kName);
    }

    void LineRenderSystem::OnRender(RenderPipelineBase* pipeline, hgl::render::vulkan::RenderCmdBuffer* cmd)
    {
        if (!pipeline)
        {
            MLogWarningF(ECSLine,"[LineRenderSystem] OnRender skipped: pipeline is null");
            return;
        }

        if (!cmd)
        {
            MLogWarningF(ECSLine,"[LineRenderSystem] OnRender skipped: cmd buffer is null");
            return;
        }

        //auto* line_pipeline = dynamic_cast<LineRenderPipeline*>(pipeline);
        pipeline->Render(cmd);
    }
}  // namespace hgl::ecs
