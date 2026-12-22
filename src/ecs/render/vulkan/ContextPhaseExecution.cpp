#include <hgl/ecs/core/render/PhaseGraph.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/systems/render/frame/RenderSystemCore.h>
#include <hgl/ecs/support/storage/FrameProfiler.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/debug/DebugChannel.h>
#include <algorithm>

namespace hgl::ecs
{
    namespace
    {
        struct PhaseGraphRecordContext
        {
            ECSContext *context = nullptr;
            const PhaseGraph *graph = nullptr;
            float delta_time = 0.0f;
        };

        bool RecordPhaseGraph(::hgl::render::vulkan::RenderCmdBuffer *,void *user_data)
        {
            auto *record = static_cast<PhaseGraphRecordContext *>(user_data);
            if(!record || !record->context || !record->graph)
                return false;

            for(int slice_index=0;slice_index<record->graph->slices.GetCount();++slice_index)
            {
                const auto &slice = record->graph->slices[slice_index];
                const ExecutionPhase update_min =
                    std::max(slice.startPhase,ExecutionPhase::RenderDrawSubmit);
                if(update_min<=slice.endPhase)
                {
                    record->context->Runner().RunRenderPhaseUpdates(update_min,
                                                                    slice.endPhase,
                                                                    record->delta_time);
                }

                record->context->Runner().RecordPreparedRenderPhaseRange(
                    slice.startPhase,
                    slice.endPhase,
                    record->delta_time,
                    false,
                    "[ECS RENDER] Render");

                if(ULRE_DEBUG_ON(PhaseGraph))
                    MLogInfoF(PhaseGraph,"[ECS RENDER] Completed slice {}",slice_index);
            }

            return true;
        }
    }

    void ECSContext::ExecutePhaseGraph(const PhaseGraph& graph,
                                       float deltaTime,
                                       const std::function<void(float)>& pre_render)
    {
        if (pre_render)
            pre_render(deltaTime);

        // 应用回调先于 Graphics Pass；调度器只包住实际的主帧绘制录制区间。
        FrameProfileSpan draw_span(FrameProfileSlot::DrawRecord);
        PhaseGraphRecordContext record{this,&graph,deltaTime};
        if(!Runner().ExecuteScheduledMainFrame(
                "ForwardPass",RecordPhaseGraph,&record,deltaTime))
        {
            MLogErrorF(ECSCore,"[ECS RENDER] FramePassScheduler failed to record ForwardPass");
        }
    }

    void ECSContext::Render(float deltaTime, const PhaseGraph& graph, const std::function<void(float)>& pre_render)
    {
        if (!active)
            return;

        // Canonical frame entry with PhaseGraph
        // phasegraph 通道：帧边界 2 行/帧 + slice 明细
        const bool graph_trace = ULRE_DEBUG_ON(PhaseGraph);

        if (graph_trace)
            MLogInfoF(PhaseGraph,"[ECS RENDER] ===== Frame Start (PhaseGraph with {} slices) =====",
                     graph.slices.GetCount());

        // ── 场景预处理（主光 CSM 阴影）已内聚到 BeginManagedRenderFrame（D6）──
        // 主帧入口统一执行，杜绝"新入口忘记调用 ⇒ 阴影静默失效"。见 Context.cpp。
        if (!render_runner.BeginManagedRenderFrame(deltaTime))
            return;

        ExecutePhaseGraph(graph, deltaTime, pre_render);
        render_runner.EndManagedRenderFrame(deltaTime);

        if (graph_trace)
            MLogInfoF(PhaseGraph,"[ECS RENDER] ===== Frame End (PhaseGraph) =====");
    }
}
