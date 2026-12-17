#include <hgl/ecs/support/line/LineRenderSystem.h>
#include <hgl/ecs/support/line/LineBuildSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/systems/render/buffer/RenderBufferUploadSystem.h>
#include <hgl/ecs/core/Context.h>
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

    void LineRenderSystem::OnRender(RenderPipelineBase* pipeline, hgl::vk::RenderCmdBuffer* cmd)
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
        //if (line_pipeline)
        //{
        //    static uint32_t s_render_begin_tick = 0;
        //    if ((++s_render_begin_tick % 60u) == 1u)
        //        MLogInfo(ECSLine, "[LineRenderSystem] Render begin: pipeline=%p cmd=%p total_lines=%u",
        //             pipeline,
        //             cmd,
        //             line_pipeline->GetTotalLineCount());
        //}

        pipeline->Render(cmd);

        //if (line_pipeline)
        //{
        //    static uint32_t s_render_end_tick = 0;
        //    if ((++s_render_end_tick % 60u) == 1u)
        //        MLogInfo(ECSLine, "[LineRenderSystem] Render end: pipeline=%p cmd=%p total_lines=%u",
        //             pipeline,
        //             cmd,
        //             line_pipeline->GetTotalLineCount());
        //}
    }
}  // namespace hgl::ecs
