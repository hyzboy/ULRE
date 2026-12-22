#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/render/SystemGroupPolicy.h>
#include<hgl/ecs/core/render/PhaseGraph.h>
#include<hgl/ecs/core/system/SystemGroup.h>
#include<hgl/render/planning/PassPlan.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/systems/render/frame/RenderSystemCore.h>
#include<hgl/ecs/support/storage/FrameProfiler.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/type/StringList.h>



DEFINE_LOGGER_MODULE(PhaseGraph)

namespace hgl
{
    namespace ecs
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

        // ========== SystemGroup Registration ==========

        void EnsureSystemGroupsRegistered(ECSContext* context)
        {
            auto& registry = SystemGroupRegistry::Get();

            if (!context)
            {
                MLogWarningF(PhaseGraph,"[PhaseGraph] EnsureSystemGroupsRegistered called with null context");
                return;
            }

            // Idempotent: register only missing groups. The installer path
            // (DefaultSystems) registers systems/pipelines; this fills in the
            // group metadata (name -> phase range) once, so per-frame graph
            // rebuilds don't Clear + rescan. New element types appearing at
            // runtime (component-driven installer) still get picked up.
            AnsiStringList element_types;
            context->GetSystemRegistry().ForEachElementType([&element_types](const AnsiString& name)
            {
                element_types.Add(name);
            });

            // Restore the deterministic name order used by the former
            // ECSContext::GetAllRenderElementTypes() facade. Element registration
            // metadata must not depend on UnorderedMap iteration order.
            AnsiStringList sorted_element_types;
            while (!element_types.IsEmpty())
            {
                AnsiString *first = nullptr;
                for (AnsiString *element_type : element_types)
                {
                    if (!element_type)
                        continue;

                    if (!first || element_type->Comp(*first) < 0)
                        first = element_type;
                }

                if (!first)
                    break;

                sorted_element_types.Add(*first);
                element_types.Delete(*first);
            }

            size_t added = 0;
            for (AnsiString *element_type : sorted_element_types)
            {
                if (!element_type)
                    continue;

                if (registry.GetGroup(element_type->c_str()))
                    continue;

                const PtrArray<std::shared_ptr<System>> *systems =
                    context->GetSystemRegistry().FindByElementType(*element_type);

                if (!systems || systems->GetCount() == 0)
                    continue;

                bool has_phase = false;
                ExecutionPhase start_phase = static_cast<ExecutionPhase>(0);
                ExecutionPhase end_phase = static_cast<ExecutionPhase>(0);

                for (const auto& system : *systems)
                {
                    if (!system)
                        continue;

                    const ExecutionPhase phase = static_cast<ExecutionPhase>(system->GetSchedule().order);
                    if (!has_phase)
                    {
                        start_phase = phase;
                        end_phase = phase;
                        has_phase = true;
                    }
                    else
                    {
                        if (phase < start_phase) start_phase = phase;
                        if (phase > end_phase) end_phase = phase;
                    }
                }

                if (!has_phase)
                    continue;

                registry.RegisterGroup(SystemGroup(std::string(element_type->c_str()), start_phase, end_phase));
                ++added;
            }

            // phasegraph 通道：注册清单只在启动/新元素类型出现时打一次（含全表 DebugPrint）
            if (added && ULRE_DEBUG_ON(PhaseGraph))
            {
                MLogInfoF(PhaseGraph,"[PhaseGraph] Registered {} system groups (total {})",
                         added, registry.GetAllGroups().size());
                registry.DebugPrint();
            }
        }

        // ========== PhaseGraph Implementations ==========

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

        SceneStats GatherSceneStats(ECSContext* context)
        {
            SceneStats stats;
            if (!context)
                return stats;

            bool active_groups[kSystemGroupCount] = {};

            // 零堆分配结构性遍历：消除逐帧 vector<const Entity*> 堆分配与 set::emplace 频繁查找
            context->ForEachAliveEntity([&active_groups](const Entity* entity)
            {
                if (!entity)
                    return;

                for (uint32_t type = 1; type < COMPONENT_TYPE_COUNT; ++type)
                {
                    if (!entity->GetComponentRow(static_cast<ComponentType>(type)))
                        continue;

                    const SystemGroupID group = GetComponentGroup(static_cast<ComponentType>(type));
                    const uint32_t group_idx = static_cast<uint32_t>(group);
                    if (group != SystemGroupID::None && group_idx < kSystemGroupCount)
                    {
                        active_groups[group_idx] = true;
                    }
                }
            });

            for (uint32_t i = 1; i < kSystemGroupCount; ++i)
            {
                if (active_groups[i])
                {
                    stats.active_render_groups.emplace(kSystemGroupNames[i]);
                }
            }

            // MLogDebug 在非 _DEBUG 被编译掉 ⇒ 改由 phasegraph 通道门控 + Info（见 doc/debug-log-channels.md §7）
            if (ULRE_DEBUG_ON(PhaseGraph))
            {
                for (const auto& group_name : stats.active_render_groups)
                {
                    MLogInfoF(PhaseGraph,"[PhaseGraph]   active group: {}", group_name.c_str());
                }
            }

            return stats;
        }

        PhaseGraph CreateAdaptivePhaseGraph(ECSContext* context, const SceneStats& stats)
        {
            PhaseGraph graph;

            auto& registry = SystemGroupRegistry::Get();
            EnsureSystemGroupsRegistered(context);

            // 组启用状态由**本世界的 stats** 即时推导（enabled 是每世界状态，不写全局注册表）。
            // 它只控制「无活动组件时跳过该系统」的空跑开销；**不再**决定 pass 数量/顺序。
            for (uint32_t group_idx = 1; group_idx < kSystemGroupCount; ++group_idx)
            {
                const SystemGroupID group_id = static_cast<SystemGroupID>(group_idx);
                const SystemGroup* group = registry.GetGroup(kSystemGroupNames[group_idx]);

                if (context)
                {
                    const bool enabled = group && stats.HasGroup(group->name);
                    context->SetSystemGroupEnabled(ToSystemGroupKey(group_id), enabled);
                }
            }

            // 注册表里存在但未列入 kSystemGroupNames 的组（理论上不该发生）：
            // 系统侧 SetRenderElementType 与组名表必须同名，否则此处会给出告警。
            for (const auto& group : registry.GetAllGroups())
            {
                if (SystemGroupFromName(group.name.c_str()) == SystemGroupID::None)
                {
                    MLogWarningF(PhaseGraph,"[PhaseGraph] 未知系统组名 '{}'（未在 kSystemGroupNames 里）⇒ 本组不启用；系统侧 SetRenderElementType 与组名表必须同名",
                        group.name.c_str());
                }
            }

            // ── 固定分段表（替代历史「按活动组派生 pass」）─────────────────────
            //
            // 渲染顺序由**固定、互不重叠**的相位分段定义，与场景内容无关：
            //   RenderDrawSubmit  → Scene（深度测试的 3D 场景图元/线条/常规文本）
            //   RenderDebug       → Gizmo（无深度测试、必须压在最上层的覆盖图元）
            //   RenderUI2D        → 2D UI（sprite 桥接的 2D 图元 / 常规 HUD 文本）
            //   RenderOverlay     → 最终全屏覆盖层（DEBUG PROF 统计文本）
            //   RenderStat        → 统计系统
            //
            // 每个 slice 只覆盖**单一**相位，相位互不重叠 ⇒ 每个系统每帧只执行一次。
            // 这同时修复了两个缺陷：
            //   1) gizmo 回归：旧逻辑最后一个 slice 的 endPhase < RenderDebug，
            //      使 RenderDebug 相位的 PrimitiveOverlayRenderSystem 不再重绘，
            //      gizmo 被后续普通图元盖掉。
            //   2) N× 重录：旧逻辑「每活动组一个 slice、slice 不做组过滤」，
            //      导致整段绘制区间按活动组数量重复录制。
            static_assert(static_cast<int32_t>(ExecutionPhase::RenderDrawSubmit)
                              == render::planning::kPhaseRenderDrawSubmit, "pass plan phase parity: DrawSubmit");
            static_assert(static_cast<int32_t>(ExecutionPhase::RenderDebug)
                              == render::planning::kPhaseRenderDebug, "pass plan phase parity: Debug");
            static_assert(static_cast<int32_t>(ExecutionPhase::RenderUI2D)
                              == render::planning::kPhaseRenderUI2D, "pass plan phase parity: UI2D");
            static_assert(static_cast<int32_t>(ExecutionPhase::RenderOverlay)
                              == render::planning::kPhaseRenderOverlay, "pass plan phase parity: Overlay");
            static_assert(static_cast<int32_t>(ExecutionPhase::RenderStat)
                              == render::planning::kPhaseRenderStat, "pass plan phase parity: Stat");

            const render::planning::RenderPassPlan plan =
                render::planning::BuildFixedRenderPassPlan();

            for (int i = 0; i < plan.slices.GetCount(); ++i)
            {
                const render::planning::RenderPassSlice &slice = plan.slices[i];
                graph.Add(PhaseSlice(static_cast<ExecutionPhase>(slice.start_phase),
                                     static_cast<ExecutionPhase>(slice.end_phase)));
            }

            return graph;
        }

    }//namespace ecs
}//namespace hgl
