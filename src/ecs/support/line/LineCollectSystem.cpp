#include <hgl/ecs/support/line/LineCollectSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/core/Context.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs
{
    LineCollectSystem::LineCollectSystem(const AnsiString& name)
        : CollectSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderCollect);
        SetRenderElementType("Line");
    }

    RenderPipelineBase* LineCollectSystem::GetPipeline(ECSContext* context)
    {
        return context->PipelineRegistry().Get(LineRenderPipeline::kName);
    }

    void LineCollectSystem::OnCollect(RenderPipelineBase* pipeline)
    {
        if (!pipeline)
        {
            MLogWarning(ECSLine, "[LineCollectSystem] OnCollect skipped: pipeline is null");
            return;
        }

        pipeline->RunCollect();

        auto* line_pipeline = dynamic_cast<LineRenderPipeline*>(pipeline);
        if (!line_pipeline)
        {
            MLogWarning(ECSLine, "[LineCollectSystem] OnCollect: pipeline is not LineRenderPipeline (ptr=%p)", pipeline);
            return;
        }

        //const LineCollectStats& stats = line_pipeline->GetCollectStats();
        //MLogInfo(ECSLine, "[LineCollectSystem] Collect summary: total=%u visible=%u skipped_empty=%u culled_visibility=%u culled_frustum=%u cull_ratio=%.3f",
        //         stats.total_components,
        //         stats.visible_components,
        //         stats.skipped_empty,
        //         stats.culled_by_visibility,
        //         stats.culled_by_frustum,
        //         stats.GetCullRatio());
    }
}  // namespace hgl::ecs
