#include <hgl/ecs/support/line/LineBuildSystem.h>
#include <hgl/ecs/support/line/LineCollectSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/core/Context.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs
{
    LineBuildSystem::LineBuildSystem(const AnsiString& name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
        SetRenderElementType("Line");
    }

    RenderPipelineBase* LineBuildSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get(LineRenderPipeline::kName);
    }

    void LineBuildSystem::OnBuild(RenderPipelineBase* pipeline)
    {
        if (!pipeline)
        {
            MLogWarning(ECSLine, "[LineBuildSystem] OnBuild skipped: pipeline is null");
            return;
        }

        //auto* line_pipeline = dynamic_cast<LineRenderPipeline*>(pipeline);
        //if (line_pipeline)
        //{
        //    const LineCollectStats& stats = line_pipeline->GetCollectStats();
        //    MLogInfo(ECSLine, "[LineBuildSystem] Build begin: visible_components=%u total_components=%u pre_total_lines=%u",
        //             stats.visible_components,
        //             stats.total_components,
        //             line_pipeline->GetTotalLineCount());
        //}

        pipeline->RunBuild();

        //if (line_pipeline)
        //{
        //    MLogInfo(ECSLine, "[LineBuildSystem] Build end: built_total_lines=%u",
        //             line_pipeline->GetTotalLineCount());
        //}
    }

}  // namespace hgl::ecs
