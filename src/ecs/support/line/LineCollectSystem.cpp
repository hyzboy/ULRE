#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/support/line/LineCollectSystem.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/render/vulkan/Context.h>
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
            MLogWarningF(ECSLine,"[LineCollectSystem] OnCollect skipped: pipeline is null");
            return;
        }

        pipeline->RunCollect();

        auto* line_pipeline = dynamic_cast<LineRenderPipeline*>(pipeline);
        if (!line_pipeline)
        {
            MLogWarningF(ECSLine, "[LineCollectSystem] OnCollect: pipeline is not LineRenderPipeline (ptr={:p})",
                         static_cast<const void*>(pipeline));
            return;
        }

        //const LineCollectStats& stats = line_pipeline->GetCollectStats();
        //MLogInfoF(ECSLine,"[LineCollectSystem] Collect summary: total={} visible={} skipped_empty={} culled_visibility={} culled_frustum={} cull_ratio={:.3f}",
        //         stats.total_components,
        //         stats.visible_components,
        //         stats.skipped_empty,
        //         stats.culled_by_visibility,
        //         stats.culled_by_frustum,
        //         stats.GetCullRatio());
    }
}  // namespace hgl::ecs
