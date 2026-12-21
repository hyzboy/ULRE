#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/systems/render/collect/SimpleLineStatsSystem.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include<hgl/debug/DebugChannel.h>

namespace hgl::ecs
{
    SimpleLineStatsSystem::SimpleLineStatsSystem(const AnsiString& name)
        : System(name)
    {
        SetExecutionPhase(ExecutionPhase::RenderStat);
        SetRenderElementType("Line");   ///< 与 Line 组共开关（见 SimpleLineCollectSystem 注释）
    }

    void SimpleLineStatsSystem::Update(float /*deltaTime*/)
    {
        if (!ULRE_DEBUG_ON(Line))
            return;

        ++frame_counter;

        if (frame_counter % log_interval != 0)
            return;

        if (!world)
            return;

        auto* raw = world->PipelineRegistry().Get(SimpleLineRenderPipeline::kName);
        if (!raw)
            return;

        auto* pipeline = static_cast<SimpleLineRenderPipeline*>(raw);
        const auto& stats = pipeline->GetCollectStats();
        const uint32_t uploaded = pipeline->GetTotalLineCount();

        LogInfoF("[SimpleLineStats] total={} visible={} skipped_empty={} culled(vis={} frustum={}) ratio={:.2f} uploaded_lines={}",
                stats.total_components,
                stats.visible_components,
                stats.skipped_empty,
                stats.culled_by_visibility,
                stats.culled_by_frustum,
                stats.GetCullRatio(),
                uploaded);
    }
}
