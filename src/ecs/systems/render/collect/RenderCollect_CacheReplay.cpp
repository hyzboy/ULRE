#include <hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include "RenderCollectInternal.h"

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/support/pipeline/RenderResource.h>
#include <hgl/ecs/support/storage/FrameProfiler.h>
#include <hgl/ecs/core/render/PrimitiveRenderItem.h>
#include <hgl/ecs/core/render/ModelTemplateRenderItem.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/ecs/support/material/MaterialVariantTable.h>
#include <hgl/ecs/support/pipeline/RenderStrategyParity.h>
#include <hgl/ecs/support/pipeline/PassCacheContract.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/render/RenderContext.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/log/Log.h>

namespace hgl::ecs
{
    using namespace hgl::ecs::detail::render_collect;

    bool RenderCollectSystem::TryCachedMainFrameCollect(const bool ambient_provider_changed,
                                                        const bool texture_binding_changed,
                                                        const bool has_active_camera)
    {
        if (!world)
            return false;

        auto &main_frame_topology = world->Runner().GetMainFrameTopology();
        const PrimitiveTopologyLedger &ledger = main_frame_topology.Ledger();
        MainFrameTopologySnapshot &snapshot = main_frame_topology.Snapshot();
        MaterialRuntimeTable *runtime_table = GetRuntimeTable(world);
        const SnapshotItemRecord *records = snapshot.GetItems();
        const int record_count = snapshot.GetItemCount();

        pass_prepare::PassCacheEligibilityInputs eligibility{};
        eligibility.has_active_camera = has_active_camera;
        eligibility.cache_enabled = main_frame_topology.IsCollectCacheEnabled();
        eligibility.main_topology_pass = world->Runner().IsMainFrameTopologyPass();
        eligibility.ambient_provider_changed = ambient_provider_changed;
        eligibility.render_target_binding_changed = texture_binding_changed;
        eligibility.last_main_collect_steady = collect_cache.IsLastMainCollectSteady();
        eligibility.gpu_cull_engaged = ledger.GetLastGPUCullEngaged();
        eligibility.snapshot_ready = snapshot.IsReady();
        eligibility.snapshot_topology_revision = snapshot.GetTopologyRevision();
        eligibility.current_topology_revision = ledger.GetTopologyRevision();
        eligibility.materialization_epoch = materialization.Epoch();
        eligibility.prepared_materialization_epoch =
            collect_cache.GetPreparedMaterializationEpoch();
        eligibility.records_available = records != nullptr;
        eligibility.record_count = record_count > 0
            ? static_cast<uint32_t>(record_count) : 0u;
        eligibility.collected_item_count = snapshot.GetCollectedItemCount();
        eligibility.runtime_table_available = runtime_table != nullptr;

        pass_prepare::PassCacheReplayPlan replay_plan{};
        replay_plan.eligibility_reject =
            pass_prepare::EvaluatePassCacheEligibility(eligibility);
        if (replay_plan.eligibility_reject
            != pass_prepare::PassCacheRejectReason::Eligible)
            return false;

        RenderFrameCache &cache = world->Runner().FrameCache();

        const size_t base_items = cache.renderItems.size();
        const uint32_t base_renderable = cache.renderableCount;

        // 4-ID 是**按 pass 解析**的（阴影程序/材质变体不同）；前面已限定主帧 pass，
        // 这里仍显式取一次，避免日后放宽前提时静默写错半边。
        const uint32_t pass_index = world->Runner().PassScope().IsShadowPass() ? 1u : 0u;

        bool ok = true;

        {
            FrameProfileSpan replay_span(FrameProfileSlot::CollectCacheReplay);

            for (int i = 0; i < record_count; ++i)
            {
                const SnapshotItemRecord &record = records[i];

                EntityID entity_id;
                entity_id.index      = record.entity_index;
                entity_id.generation = record.entity_generation;
                Entity *entity = nullptr;
                TransformAccessor transform;
                const MaterialRuntimeRow *fact_row = nullptr;
                const GPUModelRefComponent *model_ref = nullptr;
                uint32_t group_idx = 0u;

                pass_prepare::PassCacheRecordFacts facts{};
                // 非模板成员不能重放为旧图元项，必须回退完整收集。
                facts.identity_valid =
                    record.entity_index != 0xFFFFFFFFu && record.member_kind != 0u;

                // 代数不符 ⇒ nullptr（陈旧句柄在此判出）
                if (facts.identity_valid)
                {
                    entity = world->GetEntity(entity_id);
                    facts.entity_alive = entity != nullptr;
                }

                // 主颜色 pass 抑制切换必须回退完整收集，避免重放上一帧仍可见的旧成员。
                if (facts.entity_alive)
                {
                    facts.main_pass_suppressed =
                        world->Spatial().IsEntityMainPassSuppressed(entity_id);
                    if (!facts.main_pass_suppressed)
                    {
                        // P3 不再要求实体挂载 GeometryData；draw_geometry_id 已是快照权威绘制键。
                        transform = world->Spatial().GetTransformByEntity(entity_id);
                        facts.transform_valid = transform.IsValid();
                    }
                }

                // 材质共享行必须仍然活着：行被回收 ⇒ 变体/程序/管线/绑定全部失配，
                // 必须重跑完整材质链才能重建（这正是 P3 不做材质复用的边界）。
                if (facts.transform_valid)
                {
                    const MaterialRuntimeRow *material_row =
                        runtime_table->Get(record.material_row);
                    facts.material_row_alive = material_row != nullptr;

                    if (facts.material_row_alive)
                    {
                        model_ref = entity->GetComponent<GPUModelRefComponent>();
                        facts.model_ref_present = model_ref != nullptr;
                        if (facts.model_ref_present)
                        {
                            facts.template_id_valid =
                                model_ref->GetTemplateID()
                                != scene::ssbo::kInvalidModelTemplateID;
                            if (facts.template_id_valid)
                            {
                                const ModelTemplateMaterialTable *template_table =
                                    world->RenderData().TemplateMaterials();
                                const TemplateRenderBinding *binding =
                                    template_table
                                        ? template_table->FindBinding(model_ref->GetTemplateID())
                                        : nullptr;
                                facts.binding_present = binding != nullptr;
                                if (facts.binding_present)
                                {
                                    group_idx = record.member_kind - 1u;
                                    facts.group_in_range =
                                        group_idx < static_cast<uint32_t>(
                                            binding->groups.GetCount());
                                    if (facts.group_in_range)
                                    {
                                        fact_row = model_ref->IsAutomaticallyNormalized()
                                            ? material_row
                                            : runtime_table->Get(
                                                binding->groups[0].runtime_row);
                                        facts.fact_row_alive = fact_row != nullptr;
                                        if (facts.fact_row_alive)
                                        {
                                            auto *render_target =
                                                world->Environment().GetRenderTarget();
                                            auto *current_render_pass = render_target
                                                ? render_target->GetRenderPass() : nullptr;
                                            auto *graphics =
                                                world->Environment().GetGraphicsContext();
                                            auto cached_pipeline =
                                                current_render_pass && graphics
                                                    ? world->RenderData()
                                                        .GetMaterialRuntimePipelineTable()
                                                        .Borrow(entity_id,
                                                                current_render_pass,
                                                                graphics->GetRenderPassManager(),
                                                                group_idx)
                                                    : MaterialRuntimePipelineTable::PipelineBorrow();
                                            // 若该实体在当前 pass 下未解析过管线，
                                            // 则快路径不成立，主动回退完整路径重新解析。
                                            facts.pipeline_available =
                                                static_cast<bool>(cached_pipeline);
                                        }
                                    }
                                }
                            }
                        }
                    }
                }

                const pass_prepare::PassCacheRecordRejectReason record_reject =
                    pass_prepare::EvaluatePassCacheRecord(facts);
                if (record_reject != pass_prepare::PassCacheRecordRejectReason::None)
                {
                    replay_plan.record_reject = record_reject;
                    replay_plan.rejected_record_index = static_cast<uint32_t>(i);
                    ok = false;
                    break;
                }

                const uint32_t transform_id = transform.GetID();
                const uint32_t geometry_id  = record.draw_geometry_id;
                uint32_t material_id;
                uint32_t texture_id;
                ResolveMaterialFacts(world, entity_id, fact_row, material_id, texture_id);

                auto *render_target = world->Environment().GetRenderTarget();
                auto *current_render_pass = render_target ? render_target->GetRenderPass() : nullptr;

                auto item = std::make_unique<ModelTemplateRenderItem>(
                    entity_id,
                    transform,
                    record.material_row,
                    group_idx,
                    model_ref->GetTemplateID(),
                    current_render_pass,
                    world);

                item->UpdateWorldMatrix();


                // 事实必须**逐帧重发**（不可跳过）：TRS 每帧可能变；可见性权威在
                // `VisibilityDataStorage`；`GPUModelRefComponent` 的部件掩码是裸字段、
                // 无 dirty 通知。这里写的每一项都是权威值，与完整路径逐字同值。
                // 绘制键走 `record`（快照）⇒ 快路径**不读**映射 GPU 缓冲里的 params 行。
                PublishPrimitiveFacts(entity_id, transform_id, geometry_id,
                                      material_id, texture_id, pass_index, item.get(),
                                      &record);

                cache.renderItems.push_back(std::move(item));
                cache.renderableCount++;
            }

        }// CollectCacheReplay 子槽

        if (!ok)
        {
            // 回退：把本次已建出的项全部丢弃（记住入表前的水位，不假设缓存为空）。
            // 已发布的事实行写的都是**权威值**，完整路径会再写一遍同样的值 ⇒ 无需回滚。
            cache.renderItems.resize(base_items);
            cache.renderableCount = base_renderable;

            collect_cache.RecordFallback();

            return false;
        }

        replay_plan.record_count = eligibility.record_count;
        replay_plan.valid = true;

        collect_cache.RecordHit(static_cast<uint64_t>(record_count));

        FrameProfiler::Count(FrameProfileCount::CollectItems, static_cast<uint32_t>(record_count));

        cache.fast_path_engaged     = true;
        cache.passed_can_render     = static_cast<uint32_t>(record_count);
        cache.collect_candidates    = static_cast<uint32_t>(record_count);
        cache.collected_items       = static_cast<uint32_t>(record_count);
        cache.is_collect_steady     = true;
        cache.has_pending_resources = false;

        return true;
    }

    void RenderCollectSystem::ObserveCollectCacheEligibility()
    {
        if (!world)
            return;

        const PrimitiveTopologyLedger &ledger = world->Runner().GetMainFrameTopology().Ledger();

        // 本 pass 是否有资格：阴影 pass / 移动性过滤 pass 共用同一份 RenderFrameCache，
        // 它们的成员集合天然不同 ⇒ 只有「无过滤的非阴影 pass」才可能是主帧快照的消费者。
        const bool is_main_swapchain_frame =
            !world->Runner().PassScope().IsShadowPass() && world->Runner().PassScope().GetMobilityFilter() < 0;

        const uint64_t topology_now = ledger.GetTopologyRevision();

        // 干跑：首次把当前代数当作「刚发布过快照」，之后只在判定为「拓扑脏」时刷新，
        // 因为那时真实实现会重建并发布一份新快照。
        collect_cache.EnsureDryRunInitialized(topology_now);

        CollectCacheInputs in;

        in.is_main_swapchain_frame = is_main_swapchain_frame;
        in.gpu_cull_engaged        = ledger.GetLastGPUCullEngaged();
        in.has_snapshot            = true;              // 干跑：假装已有快照
        in.snapshot_ready          = true;              // 干跑：假装快照就绪
        in.snapshot_topology_rev   = collect_cache.DryRunTopologyRevision();

        const CacheRejectReason reason = ledger.Evaluate(in);

        // 本 pass 非主帧时不计入统计：它本来就不参与主帧快照，算进分母会稀释命中率。
        if (is_main_swapchain_frame)
        {
            world->Runner().GetMainFrameTopology().Ledger().RecordEligibility(reason);

            if (reason != CacheRejectReason::Eligible)
                collect_cache.AdvanceDryRun(topology_now);
        }
    }
}//namespace hgl::ecs
