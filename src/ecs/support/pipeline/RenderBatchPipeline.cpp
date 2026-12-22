#include<hgl/ecs/support/pipeline/RenderBatchPipeline.h>
#include<hgl/ecs/support/pipeline/RenderStrategyParity.h>
#include<hgl/ecs/support/pipeline/BatchPlanning.h>
#include<hgl/render/planning/BoundingVolumeCull.h>
#include<hgl/ecs/support/storage/PerfTimer.h>
#include<hgl/ecs/support/storage/FrameProfiler.h>
#include<hgl/type/ValueArray.h>
#include<source_location>
#include<cmath>
#include<cstdlib>
#include<cstdio>
#include<cstring>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/support/cull/BoundingBoxAccessor.h>
#include<hgl/ecs/components/GeometryData.h>
#include<hgl/ecs/components/ShadowProxy.h>
#include<hgl/ecs/components/GPUModelRefComponent.h>
#include<hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include<hgl/scene/ssbo/ModelTemplateRows.h>
#include<hgl/ecs/support/pipeline/PrimitiveState.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/core/render/PrimitiveRenderItem.h>
#include<hgl/ecs/core/render/ModelTemplateRenderItem.h>
#include<hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/ecs/systems/tick/TransformSystem.h>
#include<hgl/scene/module/SSBOBufferRegistry.h>
#include<hgl/graph/CameraInfo.h>
#include<hgl/scene/geo/GeometryBufferPool.h>

#include<hgl/scene/render/RenderContext.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/util/hash/FNV1a.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKObjectNameBuilder.h>
#include<hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/FrameDebugger.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKRenderPass.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/time/Time.h>
#include<algorithm>
#include<cstdint>
#include<string>
#include<unordered_map>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    namespace
    {
        struct DrawBucketDraft
        {
            uint32_t geometry_id = 0;
            uint32_t capacity = 0;
        };

        struct TemplateGroupDraft
        {
            uint32_t template_id   = 0;
            uint32_t shading_group = 0;
            uint32_t group_bucket  = 0;
            uint32_t bucket_count  = 0;
            uint32_t group_count   = 1;
            uint32_t group_table_offset = scene::kModelExpansionInvalidBucketBase;
            ::hgl::render::PrimitiveType primitive_type =
                ::hgl::render::PrimitiveType::Triangles;
        };

        struct BatchLayoutDraft
        {
            ValueArray<DrawBucketDraft> buckets;
            ValueArray<TemplateGroupDraft> template_groups;
            ValueArray<uint32_t> item_groups;

            void Clear()
            {
                buckets.Clear();
                template_groups.Clear();
                item_groups.Clear();
            }
        };

        struct PendingBatch
        {
            MaterialBatch *batch        = nullptr;
            uint32_t       bucket_first = 0;   ///< First bucket in this pass.
            uint32_t       bucket_count = 0;   ///< Bucket count / indirect command count.
            uint32_t       inst_base    = 0;   ///< Absolute arena row.
            uint32_t       inst_rows    = 0;   ///< Instance rows including alignment padding.
        };

        class PassTemplateGroupRouteCache
        {
            hgl::UnorderedMap<uint64_t, uint32_t> pass_template_group_offsets;

        public:
            bool Resolve(GPUCullSystem *gpu_cull,
                         uint32_t pass_index,
                         uint32_t template_id,
                         bool uses_instance_material,
                         uint32_t batch_index,
                         uint32_t group_count,
                         uint32_t &out_offset)
            {
                const uint64_t route_key = pass_prepare::MakeTemplateGroupRouteKey(
                    template_id, uses_instance_material, batch_index);

                if (uint32_t *offset_ptr = pass_template_group_offsets.GetValuePointer(route_key))
                {
                    out_offset = *offset_ptr;
                    return true;
                }

                if (!gpu_cull
                 || !gpu_cull->AllocateModelGroupBucketSlots(pass_index, group_count, &out_offset))
                    return false;

                pass_template_group_offsets.Add(route_key, out_offset);
                return true;
            }
        };

        // 材质来源判据已收敛为实体级自由函数 HasAnyMaterialSource(Entity*)（support/PrimitiveState.h）。

        // 材质是否含 mesh stage（ShaderGen 材质恒是——mesh 为唯一顶点路径）
        bool ProgramHasMeshStage(const ::hgl::render::vulkan::ShaderProgram *program)
        {
            if (!program)
                return false;

            for (const auto &stage : program->GetStageList())
            {
                if (stage.stage == VK_SHADER_STAGE_MESH_BIT_EXT)
                    return true;
            }

            return false;
        }

        bool BatchRequiresIndirectCommands(const MaterialBatch &batch)
        {
            // BDA 后顶点数据经行内地址寻址——所有 DrawBatch（含私有 VBO）都进
            // 同一次 vkCmdDrawMeshTasksIndirectEXT multi-draw，命令序 = 行序 1:1。
            // 凡含几何项的 batch 都需要 ICB（mesh 为唯一顶点路径，恒走间接）。
            for (auto *item : batch.items)
            {
                if (!item)
                    continue;

                // B3-iii：判据从"有每实体 CPU 几何副本"改为"行键有几何"（等价：副本只在有几何时存在）
                if (item->draw_key.HasGeometry())
                    return true;

                // 阶段 1：模板载体项自己没有 draw_key（整模型根实体，几何在模板池里），
                // 但展开后要写部件桶 ⇒ 同样必须走间接命令，否则该批被跳过、模板永不落桶。
                Entity *owner = item->GetEntity();
                const GPUModelRefComponent *ref =
                    owner ? owner->GetComponent<GPUModelRefComponent>() : nullptr;

                if (ref && ref->GetTemplateID() != scene::ssbo::kInvalidModelTemplateID)
                    return true;
                const GPUInstancedModelBatchComponent *model_batch =
                    (!ref && owner) ? owner->GetComponent<GPUInstancedModelBatchComponent>() : nullptr;
                if (model_batch && model_batch->template_id != 0u
                 && model_batch->template_id != scene::ssbo::kInvalidModelTemplateID
                 && model_batch->GetInstanceCount() > 0u)
                    return true;
            }

            return false;
        }

        bool BuildBatchLayoutDraft(ECSContext *world,
                                   GPUCullSystem *gpu_cull,
                                   TemplateFactCache &template_facts,
                                   scene::GlobalSSBOBufferRegistry *pool,
                                   uint32_t pass_index,
                                   uint32_t geometry_batch,
                                   MaterialBatch *batch,
                                   PassTemplateGroupRouteCache &route_cache,
                                   BatchLayoutDraft &draft,
                                   const char *&why)
        {
            draft.Clear();

            if (!world || !gpu_cull || !batch)
            {
                why = "批布局规划缺少上下文";
                return false;
            }

            const size_t item_count = batch->items.size();
            for (size_t i = 0; i < item_count; ++i)
                draft.item_groups.Add(UINT32_MAX);

            for (size_t i = 0; i < item_count; ++i)
            {
                const auto *tpl_item = dynamic_cast<const ModelTemplateRenderItem *>(batch->items[i]);
                Entity *owner = tpl_item ? tpl_item->GetEntity() : nullptr;
                const GPUModelRefComponent *ref =
                    owner ? owner->GetComponent<GPUModelRefComponent>() : nullptr;
                const GPUInstancedModelBatchComponent *batch_comp =
                    owner ? owner->GetComponent<GPUInstancedModelBatchComponent>() : nullptr;
                const uint32_t owner_template = ref ? ref->GetTemplateID()
                    : (batch_comp ? batch_comp->template_id : 0u);
                const uint32_t owner_instances = (!ref && batch_comp)
                    ? batch_comp->GetInstanceCount() : 1u;
                if (owner_template == 0u
                 || owner_template == scene::ssbo::kInvalidModelTemplateID
                 || owner_template != tpl_item->GetTemplateID()
                 || owner_instances == 0u)
                {
                    why = "批内项缺少有效模型模板";
                    return false;
                }

                TemplateFactCache::Result fact_result = TemplateFactCache::Result::Ok;
                uint32_t fact_vram_reads = 0;
                const TemplateFactCache::Facts *facts =
                    template_facts.Resolve(pool, owner_template, fact_result, &fact_vram_reads);
                if (fact_vram_reads > 0)
                {
                    auto& frame_cache = world->Runner().FrameCache();
                    frame_cache.vram_readback_batch += fact_vram_reads;
                    frame_cache.vram_readback_count += fact_vram_reads;
                }

                if (!facts)
                {
                    why = (fact_result == TemplateFactCache::Result::PartMissing)
                        ? "模型部件行缺失（模板 part 区间越界）"
                        : "模型模板行缺失/无部件桶（GPUModelRef 指向无效模板）";
                    return false;
                }

                const uint32_t target_group = tpl_item->GetShadingGroup();
                if (target_group >= facts->shading_group_count)
                {
                    why = "模板部件组索引超出模板声明的 shading_group_count";
                    return false;
                }

                const ModelTemplateMaterialTable *template_mat_table = world->RenderData().TemplateMaterials();
                const TemplateRenderBinding *binding = template_mat_table
                    ? template_mat_table->FindBinding(owner_template) : nullptr;

                uint32_t group_table_offset = scene::kModelExpansionInvalidBucketBase;
                if (!route_cache.Resolve(gpu_cull,
                                         pass_index,
                                         owner_template,
                                         binding && binding->uses_instance_material,
                                         geometry_batch,
                                         facts->shading_group_count,
                                         group_table_offset))
                {
                    why = "组基址表槽位耗尽（kModelExpansionGroupBucketSlotsPerPass）";
                    return false;
                }

                uint32_t grp_bucket_count = 0;
                const uint32_t *slot_geo_data = nullptr;
                const uint32_t *slot_cnt_data = nullptr;
                ::hgl::render::PrimitiveType group_primitive_type =
                    ::hgl::render::PrimitiveType::Triangles;

                if (binding && target_group < static_cast<uint32_t>(binding->groups.GetCount()))
                {
                    const TemplateShadingGroupDesc &grp_desc = binding->groups[target_group];
                    grp_bucket_count = static_cast<uint32_t>(grp_desc.slot_geometry.GetCount());
                    slot_geo_data = grp_desc.slot_geometry.GetData();
                    slot_cnt_data = grp_desc.slot_count.GetData();
                    group_primitive_type = grp_desc.primitive_type;
                }
                else if (facts->shading_group_count == 1u)
                {
                    grp_bucket_count = facts->part_bucket_count;
                    slot_geo_data = facts->slot_geometry.GetData();
                    slot_cnt_data = facts->slot_count.GetData();
                }
                else
                {
                    why = "多组模板缺少 ModelTemplateMaterialTable 绑定信息";
                    return false;
                }

                const pass_prepare::BatchTemplateGroupKey group_key{
                    owner_template, target_group, group_table_offset, group_primitive_type};
                uint32_t group_index = pass_prepare::FindBatchGroupIndex(
                    draft.template_groups, group_key,
                    [](const TemplateGroupDraft &group)
                    {
                        return pass_prepare::BatchTemplateGroupKey{
                            group.template_id,
                            group.shading_group,
                            group.group_table_offset,
                            group.primitive_type};
                    });

                if (group_index == UINT32_MAX)
                {
                    group_index = static_cast<uint32_t>(draft.template_groups.GetCount());
                    draft.template_groups.Add(TemplateGroupDraft{});

                    TemplateGroupDraft &group = draft.template_groups[static_cast<int>(group_index)];
                    group.template_id = owner_template;
                    group.shading_group = target_group;
                    group.group_bucket = static_cast<uint32_t>(draft.buckets.GetCount());
                    group.bucket_count = grp_bucket_count;
                    group.group_count = facts->shading_group_count;
                    group.group_table_offset = group_table_offset;
                    group.primitive_type = group_primitive_type;

                    for (uint32_t slot = 0; slot < grp_bucket_count; ++slot)
                    {
                        DrawBucketDraft bucket;
                        bucket.geometry_id = slot_geo_data ? slot_geo_data[slot] : 0u;
                        draft.buckets.Add(bucket);
                    }
                }

                const TemplateGroupDraft &group = draft.template_groups[static_cast<int>(group_index)];
                for (uint32_t slot = 0; slot < group.bucket_count; ++slot)
                {
                    if (slot_cnt_data)
                        draft.buckets[static_cast<int>(group.group_bucket + slot)].capacity
                            += slot_cnt_data[slot] * owner_instances;
                }

                draft.item_groups[static_cast<int>(i)] = group_index;
            }

            return true;
        }

        uint32_t GetBatchDispatchMode(const ::hgl::render::vulkan::ShaderProgram *program)
        {
            if (!program)
                return GPUCullSystem::kBatchDispatchDirect;

            const auto &stages = program->GetStageList();
            for (int i = 0; i < stages.GetCount(); ++i)
                if (stages[i].stage == VK_SHADER_STAGE_TASK_BIT_EXT)
                    return GPUCullSystem::kBatchDispatchMeshlet;

            return GPUCullSystem::kBatchDispatchDirect;
        }

        uint32_t GetBatchDispatchFlags(const MaterialBatch *batch)
        {
            if (!batch)
                return 0u;

            uint32_t flags = 0u;
            if(GetBatchDispatchMode(batch->key.shader_program)
                    == GPUCullSystem::kBatchDispatchMeshlet
                && batch->pipeline_config.cull_mode == ::hgl::mtl::MaterialCullMode::Back)
                flags |= GPUCullSystem::kBatchDispatchFlagAllowBackfaceConeCull;

            flags |= static_cast<uint32_t>(batch->depth_prepass_role)
                << BatchLayoutStaging::kDispatchFlagDepthPrepassRoleShift;
            return flags;
        }

        void WriteBucketLayout(GPUCullSystem *gpu_cull,
                               uint32_t pass_index,
                               const BatchLayoutDraft &draft,
                               uint32_t topology,
                               uint32_t group_size,
                               uint32_t dispatch_mode,
                               uint32_t dispatch_flags,
                               uint32_t &next_index,
                               uint32_t &row_cursor,
                               uint32_t &total_items)
        {
            for (int bucket_index = 0; bucket_index < draft.buckets.GetCount(); ++bucket_index)
            {
                const uint32_t capacity = draft.buckets[bucket_index].capacity;
                gpu_cull->SetBatchLayout(pass_index, next_index, row_cursor, capacity,
                                         topology, group_size, dispatch_mode,
                                         dispatch_flags);
                ++next_index;

                // T3i: 4-row alignment keeps all pushed row addresses 16-byte aligned.
                row_cursor = (row_cursor + capacity + 3u) & ~3u;
                total_items += capacity;
            }
        }

        void CommitTemplateGroupRoutes(ECSContext *world,
                                       GPUCullSystem *gpu_cull,
                                       uint32_t pass_index,
                                       MaterialBatch *batch,
                                       const BatchLayoutDraft &draft,
                                       uint32_t bucket_first)
        {
            for (size_t i = 0; i < batch->items.size(); ++i)
            {
                Entity *owner = batch->items[i]->GetEntity();
                const uint32_t group_index = draft.item_groups.IsEmpty()
                    ? UINT32_MAX : draft.item_groups[static_cast<int>(i)];

                if (group_index == UINT32_MAX)
                    continue;

                const TemplateGroupDraft &group = draft.template_groups[static_cast<int>(group_index)];
                const auto *item = dynamic_cast<const PrimitiveRenderItem *>(batch->items[i]);
                const auto *row = item ? item->GetMaterialRuntimeRow() : nullptr;
                const auto *binding =
                    world->RenderData().TemplateMaterials()->FindBinding(group.template_id);

                gpu_cull->SetModelGroupBucketBase(pass_index, group.group_table_offset,
                                                  group.shading_group,
                                                  bucket_first + group.group_bucket,
                                                  row ? row->data_index_row : 0u,
                                                  row && row->material_texture_configuration.IsValid()
                                                    ? row->material_texture_configuration.row_index : 0u,
                                                  row && binding && binding->owns_gpu_rows
                                                      && !binding->uses_instance_material);
                gpu_cull->SetModelEntityGroupOffset(pass_index, owner->GetEntityID().index,
                                                    group.group_table_offset);
            }
        }

        uint32_t ApplyPendingGPUCullOverrides(GPUCullSystem *gpu_cull,
                                              const PendingBatch *pending,
                                              uint32_t pending_count,
                                              uint32_t pass_index)
        {
            uint32_t engaged = 0;

            for (uint32_t i = 0; i < pending_count; ++i)
            {
                if (gpu_cull->ApplyGPUCullOverrideHook(pending[i].batch,
                                                       pending[i].bucket_first,
                                                       pending[i].bucket_count,
                                                       pending[i].inst_base,
                                                       pending[i].inst_rows,
                                                       pass_index))
                    ++engaged;
            }

            return engaged;
        }


        // A6-2b/b3：BDA 后无 per-material SSBO 绑定差异（材质数据/顶点流全走行内
        // 地址与 pc_root），合批 key 只按 shader+pipeline 区分——同 shader 即同批。
    }

    bool RenderBatchPipeline::PrepareFrame(ECSContext* ctx)
    {
        if (!ctx)
            return false;

        // §2 #11（2026-10-11）：**每帧只准备一次**的真守卫。
        // `PrimitiveRenderPipeline::RunCull/RunSort/RunBuild` 各自调用本函数 ⇒ 原实现每帧最多
        // 做三遍同样的帧前准备（其中 Sort 那遍没有任何下游动作）。守卫 = 帧序列号 + 结果缓存：
        // 同一帧的后续调用直接返回首次结果（含失败），下一帧才开始重新准备。
        //
        // ⚠ 键必须是 `RenderFrameCache::frame_serial`（每次 BeginFrame 自增），**不能**是
        // `ECSContext::Runner().GetFrameIndex()`：后者是驱动相机的**帧槽号**，离屏 pass 恒为该 RT 的
        // 固定槽 ⇒ 离屏世界永不推进 ⇒ 首帧准备失败（首帧 renderItems 必为空）被永久缓存，
        // `RunBatching()` 再也不被调用、`materialBatches` 恒空 ⇒ 离屏世界永不绘制
        // （RenderToTexture / RenderToTextureColorDepth 两例的最终根因）。
        auto& cache = ctx->Runner().FrameCache();
        const uint32_t frame_serial = cache.frame_serial;

        if (prepared_frame_ == frame_serial)
            return prepared_frame_ok_;

        ++prepare_frame_count_;
        prepared_frame_      = frame_serial;
        prepared_frame_ok_   = PrepareFrameInternal(ctx);

        return prepared_frame_ok_;
    }

    bool RenderBatchPipeline::PrepareFrameInternal(ECSContext* ctx)
    {
        if (!ctx)
            return false;

        world = ctx;
        auto& cache = world->Runner().FrameCache();
        if (cache.renderItems.empty())
            return false;

        camera_info = cache.cameraInfo;
        if (!camera_info)
            return false;

        if (!device)
            device = world->Environment().GetGPUDevice();

        return true;
    }

    // ULRE_DEBUG.toml 的 channels.perf = true 计时代（三处独立累计，函数内 static ⇒ 零头文件改动）：
    //   cull  = PerformFrustumCulling 的 CPU 时间（形态 B 接管帧 = 0）
    //   batch = RunBatching 的 CPU 时间（形态 B guard+接管帧仍要建批，含差异）
    // 计时器/RAII 段本体见 `support/PerfTimer.h`（与 `GPUCullSystem` 的派发计时共用一份实现）。
    void RenderBatchPipeline::RunCulling()
    {
        static PerfTimer s_cull_timer("cpu_cull");

        // T3f-2（形态 B，判据 2）：上一帧 guard 判定接管 ⇒ 本帧**跳过 CPU 剔除**。
        // 时序口径：guard 在 `FinalizeBatches()`（RenderBatch，批建成*之后*）评估，
        // 批成员资格在 `BuildMaterialBatches` 按 isVisible 过滤 ⇒ "跳不跳"只能取
        // **上一帧**的结果；稳态下批 = 全项（新 item 默认 isVisible=true），
        // 幸存数 ≤ 批容量 ⇒ DrawBatch 记账的 maxDrawCount 是**真上界**，不会截绘制。
        // 交接帧（上帧接管、本帧前提破了）：批全项但不接管 = 一帧过画（屏内观感
        // 无损、guard 已报错），下一帧 cull 恢复。shadow pass 同样跳（caster 全进
        // 阴影图 = 多画不出错，首版口径，见设计稿 §8.3）。
        if (world && IsGPUCullFullTakeoverActive())   // T3i：只有全量接管才跳过 CPU 剔除
            return;

        const uint64_t t0 = GetUptimeUs();
        PerformFrustumCulling();
        if (s_cull_timer.Active())
            s_cull_timer.Add(DeltaUs(t0));
    }

    void RenderBatchPipeline::RunBatching()
    {
        static PerfTimer s_batch_timer("batching");

        const uint64_t t0 = GetUptimeUs();
        {
            FrameProfileSpan build_span(FrameProfileSlot::BatchBuildMaterial);
            BuildMaterialBatches();
        }
        {
            FrameProfileSpan finalize_span(FrameProfileSlot::BatchFinalize);
            FinalizeBatches();
        }
        if (s_batch_timer.Active())
            s_batch_timer.Add(DeltaUs(t0));
    }

    void RenderBatchPipeline::PerformFrustumCulling()
    {
        if (!world || !camera_info)
            return;

        auto& cache = world->Runner().FrameCache();

        frustum.SetMatrix(camera_info->vp);

        for (auto& itemPtr : cache.renderItems)
        {
            RenderItem* item = itemPtr.get();
            if (!item || !item->isVisible)
                continue;

            auto entity = item->GetEntity();
            if (!entity)
                continue;

            const BoundingBoxAccessor bbox = world->Spatial().GetBoundingBoxByEntity(entity->GetEntityID());

            if (bbox.IsValid())
            {
                if (bbox.HasWorldBounds())
                    item->isVisible = TestFrustumWithWorldAABB(item, bbox.GetWorldBounds());
                else
                    item->isVisible = TestFrustumWithLocalAABB(item, bbox.GetCenter(), bbox.GetExtents());
            }
            else
            {
                item->isVisible = TestFrustumWithBoundingSphere(item);
            }
        }
    }

    bool RenderBatchPipeline::TestFrustumWithWorldAABB(RenderItem* item, const math::AABB& world_aabb)
    {
        //worldAABB 已包含实体缩放，可直接用 P/N 顶点法做精确判定
        return frustum.BoxIn(world_aabb) != math::Frustum::Scope::OUTSIDE;
    }

    bool RenderBatchPipeline::TestFrustumWithLocalAABB(RenderItem* item, const glm::vec3& local_center, const glm::vec3& local_extents)
    {
        const glm::mat4 worldMat = item->GetWorldMatrix();
        const glm::vec3 world_center = glm::vec3(worldMat * glm::vec4(local_center, 1.0f));

        //本地尺寸必须乘以世界缩放，否则放大的实体会被误剔除
        const float radius = ::hgl::render::planning::ToWorldBoundingRadius(glm::length(local_extents), worldMat);

        return frustum.SphereIn(world_center, radius) != math::Frustum::Scope::OUTSIDE;
    }

    bool RenderBatchPipeline::TestFrustumWithBoundingSphere(RenderItem* item)
    {
        auto* prim_item = dynamic_cast<PrimitiveRenderItem*>(item);
        if (!prim_item)
            return true;  // No bounding sphere data for this item type — keep visible
        Entity *owner = item->GetEntity();
        if (!owner)
            return false;

        auto transform = item->GetTransform();
        if (!transform.IsValid())
            return false;

        // A5a：包围球半径随几何状态迁入 GeometryData 组件（实体级查询，不在组件内缓存）
        const GeometryData *geometry = nullptr;
        if (ECSContext *context = owner->GetContextAs<hgl::ecs::ECSContext>())
            geometry = context->GetGeometryData(owner);

        const float boundingRadius = geometry ? geometry->GetBoundingRadius() : 0.0f;

        if (boundingRadius <= 0.0f)
            return true;

        const glm::vec3 worldPos = transform.GetWorldPosition();

        //GetBoundingRadius() 由几何体本地 AABB 求得，不含实体缩放，这里补上世界缩放
        const float worldRadius = ::hgl::render::planning::ToWorldBoundingRadius(boundingRadius, item->GetWorldMatrix());

        return frustum.SphereIn(worldPos, worldRadius) != math::Frustum::Scope::OUTSIDE;
    }


    scene::BufferManager* RenderBatchPipeline::GetBufferManager() const
    {
        // W7：GetGraphicsContext() 已内置 render_ctx fallback
        auto *gc = world ? world->Environment().GetGraphicsContext() : nullptr;
        return gc ? gc->GetBufferManager() : nullptr;
    }

    void RenderBatchPipeline::FinalizeBatch(MaterialBatch& batch)
    {
        // 本批次的**世界表**（WorldAddresses）本帧槽地址：表内各列（相机行 / 实体 4-ID 表 / 光源行 …）
        // 都是世界私有地址 —— 多世界渲染只换这一个指针。表地址随世界、随帧槽 ⇒ 每批重取。
        batch.world_addresses_address = world
            ? world->GPUResources().GetWorldAddressesAddress() : 0;

        for (auto *item : batch.items)
        {

            if (auto *prim_item = dynamic_cast<PrimitiveRenderItem *>(item))
            {
                // A4：材质运行期绑定在世界的**共享行**上（RenderItem 只持行号）。
                if (const MaterialRuntimeRow *mat_row = prim_item->GetMaterialRuntimeRow())
                {
                    if (mat_row->material_texture_zero_row_gpu)
                        batch.texture_reference_base_addr = mat_row->material_texture_zero_row_gpu;
                    else if (mat_row->material_texture_row_gpu)
                        batch.texture_reference_base_addr =
                            mat_row->material_texture_row_gpu -
                            uint64_t(mat_row->material_texture_configuration.row_index) *
                            uint64_t(mat_row->material_texture_configuration.row_stride);
                }
            }
        }

        // 批级纹理引用基址诊断（ULRE_DEBUG.toml 的 channels.binding = true）：「纹理不生效」的第一现场——
        // base==0 ⇒ push 出去的 addr_texture_references 是 0 ⇒ 着色器 MTL_TEX 解引用
        // 地址 0 ⇒ tex_handle=0 ⇒ SampleOptional 走 fallback 1.0（alpha 恒 1，
        // dither/blend 全部看不出效果）。
        if (ULRE_DEBUG_ON(Binding))
        {
            static uint32_t s_texture_base_reported = 0;

            if (s_texture_base_reported < 12)
            {
                ++s_texture_base_reported;

                MLogInfoF(ECSRender,"[BatchTextureRef] batch_items={} base=0x{:x}",
                         uint32_t(batch.items.size()),
                         static_cast<unsigned long long>(batch.texture_reference_base_addr));
            }
        }
    }

    void RenderBatchPipeline::BuildMaterialBatches()
    {
        if (!world)
            return;

        auto& cache = world->Runner().FrameCache();

        TransformAssignmentBuffer* shared_transform_buffer = nullptr;
        if (auto transform_system = world->GetSystem<TransformSystem>())
        {
            shared_transform_buffer = transform_system->GetTransformBuffer();
        }

        auto buffer_manager = GetBufferManager();
        // 当前渲染目标唯一权威：world->Environment().GetRenderTarget()（RenderContext 副本已删除）
        auto* rt = world ? world->Environment().GetRenderTarget() : nullptr;
        auto* current_render_pass = rt ? rt->GetRenderPass() : nullptr;
        auto* graphics = world->Environment().GetGraphicsContext();

        // ── P4：稳态重放（先校验每项租约及身份，再复用批次归属）─────────
        MaterialBatchPlanCache::Slot *plan_slot = batch_plan_cache.Acquire(current_render_pass);

        if (plan_slot && current_render_pass
         && batch_plan_cache.TryReplay(cache, *plan_slot, *current_render_pass,
                                       graphics ? graphics->GetRenderPassManager() : nullptr,
                                       world->Runner().GetMainFrameTopology().Ledger(),
                                       shared_transform_buffer, buffer_manager, device))
        {
            return;
        }

        ValueArray<MaterialBatchPlanCache::CachedBatchPlan> new_plan;
        ValueArray<uint32_t>                       new_item_batch;

        for (auto& itemPtr : cache.renderItems)
        {
            RenderItem* item = itemPtr.get();
            if (!item || !item->isVisible)
                continue;

            auto* shader_prog = item->GetShaderProgram();
            auto* pipeline = item->GetPipeline(current_render_pass);
            auto* prim_item = dynamic_cast<PrimitiveRenderItem*>(item);
            const MaterialRuntimeRow *material_row = prim_item ? prim_item->GetMaterialRuntimeRow() : nullptr;

            if (prim_item)
            {
                const bool needs_recipe_rows = shader_prog
                    && shader_prog->RequiresRecipeRuntimeRows();
                const bool missing_rows = needs_recipe_rows
                                       && (!material_row
                                        || material_row->data_index_row == uint32_t(-1));
                if (missing_rows)
                {
                    new_item_batch.Add(MaterialBatchPlanCache::kNoPlanBatch);

                    LogWarningF("[RenderBatchPipeline] Skip primitive item: unresolved recipe rows. shader_prog={}",
                               shader_prog ? shader_prog->GetName().c_str() : "<null>");
                    continue;
                }
            }

            if (!shader_prog || !pipeline)
            {
                // A7b：「有无材质来源」不再用于**静默**这条失败告警 —— 无材质来源的图元
                // 现在会走回退（错误）材质进入批次，其管线解析失败同样必须留痕，不能因为
                // 它“本来没有材质”就无声跳过（这正是被用户拍板取消的那条旧语义）。
                new_item_batch.Add(MaterialBatchPlanCache::kNoPlanBatch);

                LogWarningF("[RenderBatchPipeline] Skip primitive item: unresolved runtime pipeline. shader_prog={} render_pass={:p}",
                            shader_prog ? shader_prog->GetName().c_str() : "<null>",
                            static_cast<const void*>(current_render_pass));
                continue;
            }

            MaterialDepthPrepassRole depth_prepass_role =
                prim_item
                    ? prim_item->GetDepthPrepassRole(current_render_pass)
                    : MaterialDepthPrepassRole::None;
            ::hgl::render::vulkan::Pipeline *depth_prepass_pipeline =
                prim_item
                    ? prim_item->GetDepthPrepassPipeline(current_render_pass)
                    : nullptr;
            ::hgl::render::vulkan::ShaderProgram *depth_prepass_program =
                prim_item
                    ? prim_item->GetDepthPrepassProgram(current_render_pass)
                    : nullptr;
            if(depth_prepass_role!=MaterialDepthPrepassRole::None
                && (!depth_prepass_pipeline || !depth_prepass_program))
            {
                MLogWarningF(ECSRender,"[RenderBatchPipeline] Missing depth-prepass pipeline/program for entity={}; routing it as role=None",
                            prim_item->GetEntityID().index);
                depth_prepass_role = MaterialDepthPrepassRole::None;
                depth_prepass_pipeline = nullptr;
                depth_prepass_program = nullptr;
            }

            // EDS 1/2/3：管线对象只由 Shader Stages + FBO 附件格式决定，**不含**渲染状态
            // ⇒ 键必须再带上「本实例在本 pass 下解析出的动态渲染状态」，否则双面/单面、
            // 混合/不透明等形态不同的图元会落进同一批，后者套用前者的状态（历史 bug）。
            // 深度预通道角色与管线也进入批键，避免不同 prepass 程序被合入同一 draw batch。
            ShaderProgramPipelineKey key(current_render_pass,
                                         shader_prog,
                                         pipeline,
                                         prim_item
                                            ? prim_item->GetPipelineConfig(current_render_pass)
                                            : ::hgl::mtl::MaterialPipelineConfig{},
                                         depth_prepass_pipeline,
                                         depth_prepass_program,
                                         depth_prepass_role,
                                         depth_prepass_pipeline && prim_item ? prim_item->GetBorrowedDepthPipelineHandle() : PipelineHandle(),
                                         depth_prepass_pipeline && prim_item ? prim_item->GetDepthPrepassPassHandle(current_render_pass) : RenderPassHandle());
            auto* batch_ptr = cache.materialBatches.GetValuePointer(key);

            // 计划批下标（线性查找：批数极少，实测 1~2；仅慢路径执行）
            MaterialBatchPlanCache::CachedBatchPlan plan_entry{};
            plan_entry.key = key;
            const uint32_t plan_batch = pass_prepare::FindOrAppendBatchPlan(
                new_plan, plan_entry,
                [](const MaterialBatchPlanCache::CachedBatchPlan &entry)
                    -> const ShaderProgramPipelineKey &
                {
                    return entry.key;
                },
                [](const ShaderProgramPipelineKey &lhs,
                   const ShaderProgramPipelineKey &rhs)
                {
                    return lhs == rhs;
                });

            ++new_plan[static_cast<int>(plan_batch)].item_count;
            new_item_batch.Add(plan_batch);

            if (!batch_ptr)
            {
                auto batch = std::make_unique<MaterialBatch>(key, device, buffer_manager);
                batch->transform_buffer = shared_transform_buffer;
                batch->AddItem(item);
                cache.materialBatches[key] = std::move(batch);
            }
            else
            {
                (*batch_ptr)->buffer_manager = buffer_manager;
                (*batch_ptr)->transform_buffer = shared_transform_buffer;
                (*batch_ptr)->AddItem(item);
            }
        }

        // ── 计划整体重存（拒绝半成品：只有跑完全程才提交）──────────────────────
        if (plan_slot)
        {
            const PrimitiveTopologyLedger &ledger = world->Runner().GetMainFrameTopology().Ledger();

            uint32_t visible_count = 0;
            const uint64_t item_sig = batch_plan_cache.ComputeSignature(cache, visible_count);

            batch_plan_cache.Store(*plan_slot,
                                   ledger.GetTopologyRevision(),
                                   ledger.GetDynamicFactRevision(DynamicFactChange::MaterialContent),
                                   item_sig,
                                   visible_count,
                                   std::move(new_plan),
                                   std::move(new_item_batch));
        }

        FrameProfiler::Count(FrameProfileCount::Batches, cache.materialBatches.GetCount());

    }

    void RenderBatchPipeline::TryApplyGPUCullOverride()
    {
        static PerfTimer s_guard_timer("guard_hook");
        const PerfSpan guard_span(s_guard_timer);   // RAII：多点 return 出口统一累计
        FrameProfileSpan guard_prof_span(FrameProfileSlot::BatchGPUCullGuard);

        auto& cache = world->Runner().FrameCache();

        // 每帧先复位（评估失败/从未评估 ⇒ 恒不接管；collect 读本记账）
        ++gpu_cull_override_eval_frame_;

        // A6-d T2：**接管已强制**（opt-in 面整体删除）——主帧 mesh 批恒走 GPU 路径，
        // 不再有「未启用就不接管」的活口；本函数只剩「系统在不在」这一道检查。
        auto gpu_cull = world->GetSystem<GPUCullSystem>();
        if (!gpu_cull)
            return;

        // 延迟初始化与**首次批装配**同帧：guard 相位（RenderBatch）早于系统的 Update
        // 相位（RenderFrameSync）⇒ 不在此确保，新世界首帧的标签/布局写入会拿到空缓冲，
        // 布局永不落、该世界永不画（RTT 两例根因；每帧驱动的世界则只闪首帧、无人报故）。
        if (!gpu_cull->EnsureInitialized())
            return;

        // T4c3b/c：**两 pass 都可接管**（早期退已删）。
        // T4c3 首试失败的根因不在"两 pass 接管"本身，而在**行内容并非 pass 无关**：
        // 4-ID 表（transform/geometry/material/texture）由 collect 按 pass 写，而 gather
        // 当时只读主帧那一半 ⇒ 阴影行带的是主帧的材质变体（阴影程序按 pass 解析材质
        // ⇒ 遮罩/变体用错 ⇒ ATS 契约破、Cascade 挂）。T4c3a 已把 4-ID 表按 pass 分半，
        // 本批把 gather 的读点也按 pass 取（见 `entity_gpu_cull.glsl` 的 `ids_blk`）。
        //
        // 每 pass 自治：各写各的**块**（`pass*kBatchBlockStride`）、各占各的**竞技场扇区**
        //（`ArenaSectorBase(pass)`）、各读各的 4-ID 半、各记各的**切片**（绘制侧按当前
        // pass 取 `MaterialBatch::gpu_slice[pass]`）。自洽性依据：派发本就**每 RT 一次**
        //（主帧槽 + 阴影离屏槽），每槽的布局只由"该槽自己的那次批装配"写 ⇒ 行、标签、
        // 计数、切片全在同槽内闭环，不存在跨槽读取。
        const uint32_t pass_index = world->Runner().PassScope().IsShadowPass() ? RenderPassSlot::Shadow
                                                                 : RenderPassSlot::Main;

        // T3.1：本 pass 的桶组基址块**先清回哨兵**（上一帧布局对本帧无效）。
        // 只清本 pass 那半块：两 pass 的装配同帧先后发生，整表清空会抹掉另一半。
        gpu_cull->ResetModelBucketBases(pass_index);
        gpu_cull->ResetModelGroupBucketSlots(pass_index);

        // ── T3i（③ 多批）：逐批评估 + 共享竞技场切片装配 ──────────────────────
        // 迭代顺序 = `cache.materialBatches` 的 map 键序（确定性）⇒ 批号帧间稳定；
        // 未接管的批**标签留无效** ⇒ cull 不为其写行、CPU 路径照旧绘制（按批粒度：
        // 一批不满足前提不牵连其余批）——单次派发 + 标签设计白拿的粒度。
        auto *gc = world->Environment().GetGraphicsContext();
        auto *pool = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;

        // A6-d T4b：拒 = **fail-fast**（不再回 CPU 账兜底）。依据 `GPUCullSystem::kMaxBatches`
        // 的拍板政策：容量是冻结值，超限 = 项目 bug ⇒ 不扩容、不静默丢批；也不许"退回 CPU 账"
        // 把问题伪装成正常渲染。
        // 批 1.3 C5：闩改**每实例**（原先的进程级 static 告警闩 ⇒ 第二个世界静默）
        // ⇒ 该 lambda 必须捕获 this。
        auto reject = [this](const char *why, const char *batch_name, MaterialBatch *b)
        {
            if (!gpu_cull_reject_warned_)
            {
                gpu_cull_reject_warned_ = true;
                MLogErrorF(ECSRender,"[T3i] GPU cull draw override 该批前提不满足：{}（批={}）⇒ fail-fast：该批本帧**不绘制**（容量/前提为拍板冻结值，超限属项目 bug；不回 CPU 账、不静默丢批）",
                          why, batch_name ? batch_name : "<null>");
            }

            // 「不绘制」的落法 = 清空批内项：下游（FinalizeBatch 的排序/聚簇，以及两个绘制
            // 系统的 `items.empty()` 早退）都以空批跳过 ⇒ 不发绘制命令（CPU 侧的 ICB / 行表
            // 构建链已随 2026-10-14 批 D 整族删除）。标签留无效 ⇒ cull 也不为本批写行。
            if (b)
                b->items.Clear();
        };

        PendingBatch pending[GPUCullSystem::kMaxBatches];
        uint32_t pending_count = 0;

        uint32_t next_index = 0;
        // 诊断接线（`ULRE_DEBUG.toml` 的 `channels.batch/cull = true`）：逐帧/逐 pass 记录接管评估的出口与关键量——
        // "某帧 count=0"这类症状必须靠它定位（帧摘要只看一张图，看不见帧间差异）。
        const bool s_takeover_trace = ULRE_DEBUG_ON(Batch);
        // T4c3c：切片起点 = 本 pass 的竞技场扇区（主帧 0 / 阴影 kArenaRowsPerPass，单源 40960）⇒ 两 pass 行集互不覆盖。
        uint32_t row_cursor = GPUCullSystem::ArenaSectorBase(pass_index);
        uint32_t total_items = 0;
        uint32_t tagged_items = 0;   // 诊断：本帧打上标签的项数
        uint32_t geometry_batches = 0;
        uint32_t *tags = nullptr;

        BatchLayoutDraft batch_plan;
        ValueArray<DrawBucketDraft> &bucket_drafts = batch_plan.buckets;

        // A shared template can have different effective bindings in this pass.
        // Packing two uint32 IDs is lossless; equality is not based on a hash.
        PassTemplateGroupRouteCache route_cache;

        // P4：模板事实缓存的失效检查（每帧 O(1)：两个代数比对）
        template_facts.Refresh(world->Runner().GetMainFrameTopology().Ledger());

        for (auto& pair : cache.materialBatches)
        {
            MaterialBatch *b = pair.second.get();

            if (!b || b->items.empty() || !BatchRequiresIndirectCommands(*b))
                continue;

            ++geometry_batches;
            FrameProfiler::Count(FrameProfileCount::BucketGroups, 1);

            const char *batch_name = b->key.shader_program
                ? b->key.shader_program->GetName().c_str() : "<null>";

            // 逐批前提（一条不满足 ⇒ **仅该批**不接管）
            //
            // A6-c：原「批无 mesh stage」拒绝条件已删——它是**重复前提**：mesh 是本引擎唯一
            // 的顶点路径（见 `BatchRequiresIndirectCommands` 注释）⇒ 能进行到这里的批必然有
            // mesh stage（全家族台架零命中，2026-10-05）。
            //（T4c4 起那条"写不出 mesh 命令"的兜底已随 CPU 命令链删除；2026-10-14 批 D 又删掉
            //  本类里同名的那套 mesh per-draw 参数表构建 —— 两者都已不在。）
            const char *why = nullptr;

            pass_prepare::BatchRangePlan range_plan{};
            if (!pass_prepare::CanBeginBatchRange(
                    next_index, GPUCullSystem::kMaxBatches))
                why = "接管素材桶数超 kMaxBatches(1024)";
            else if (!BuildBatchLayoutDraft(world,
                                            gpu_cull.get(),
                                            template_facts,
                                            pool,
                                            pass_index,
                                            geometry_batches,
                                            b,
                                            route_cache,
                                            batch_plan,
                                            why))
            {
                if (!why)
                    why = "批布局规划失败";
            }

            if (!why)
            {
                const uint32_t sector_begin = GPUCullSystem::ArenaSectorBase(pass_index);
                const uint32_t sector_end   = sector_begin + GPUCullSystem::kArenaRowsPerPass;
                range_plan = pass_prepare::PlanBatchRangeWithLookup(
                    next_index,
                    static_cast<uint32_t>(bucket_drafts.GetCount()),
                    [&bucket_drafts](const uint32_t bucket_index)
                    {
                        return bucket_drafts[static_cast<int>(bucket_index)].capacity;
                    },
                    row_cursor, sector_begin, sector_end,
                    GPUCullSystem::kMaxBatches,
                    BatchLayoutStaging::kSliceRowAlignment);
                if (!range_plan.accepted)
                {
                    if (range_plan.reject_reason
                            == pass_prepare::BatchRangeRejectReason::BatchCapacityExceeded
                     || range_plan.reject_reason
                            == pass_prepare::BatchRangeRejectReason::BucketCapacityExceeded)
                        why = "接管素材桶数超 kMaxBatches(1024)";
                    else
                        why = "竞技场实例行超容量（kArenaRowsPerPass）";
                }
            }

            if (why)
            {
                reject(why, batch_name, b);
                continue;
            }

            // 首个可接管批时取标签数组（进入即整表无效初值）
            if (!tags)
            {
                tags = gpu_cull->BeginBatchTagWrite(pass_index);
                if (!tags)
                {
                    // 响亮（A6-d T4b 政策：不许静默丢接管）：Map 失败 = 设备/资源问题
                    MLogErrorF(ECSRender,"[T3i] GPU cull draw override：BeginBatchTagWrite 拿不到标签映射（世界={} pass={}）⇒ 本帧不接管",
                              world->GetName().c_str(), pass_index);
                    return;
                }
            }

            const uint32_t bucket_total = range_plan.bucket_count;
            const uint32_t bucket_first = range_plan.bucket_first;
            const uint32_t inst_base    = range_plan.inst_base;

            // A6 前置：把本批的 dispatch 档随行下发（gather 按档选 X 公式）——
            // 线的 X 按段数、组大小 64，其余按顶点数、组大小 192，两值都出自
            // `MeshDispatchGroupSize()` 单一真源（CPU 的 ICB 组装同源 ⇒ 两条账不分叉）。
            // 同批同 shader ⇒ 档与组大小对整批所有桶同值。
            const bool batch_is_lines =
                b->key.shader_program->GetPrimitiveType() == ::hgl::render::PrimitiveType::Lines;
            const uint32_t topology = batch_is_lines
                ? GPUCullSystem::kBatchTopologyLines
                : GPUCullSystem::kBatchTopologyTriangles;
            const uint32_t group_size = MeshDispatchGroupSize(batch_is_lines);
            const uint32_t dispatch_mode = GetBatchDispatchMode(b->key.shader_program);
            const uint32_t dispatch_flags = GetBatchDispatchFlags(b);

            WriteBucketLayout(gpu_cull.get(), pass_index, batch_plan, topology, group_size,
                              dispatch_mode, dispatch_flags,
                              next_index, row_cursor, total_items);
            CommitTemplateGroupRoutes(world, gpu_cull.get(), pass_index, b, batch_plan, bucket_first);

            if (s_takeover_trace)
                tagged_items += uint32_t(b->items.size());   // 诊断：本帧本 pass 打上标签的项数

            // 诊断（`ULRE_DEBUG.toml` 的 `channels.batch = true`）：本批的桶构成。
            // 实例化是否把某些项并进同一条命令，只能从这里看；没有它就只能靠像素差反推
            // （而带旋转 gizmo 的示例根本无法跨运行对比），排查成本极高。
            if (s_takeover_trace)
            {
                AnsiString bucket_list;

                for (uint32_t k = 0; k < bucket_total; ++k)
                {
                    if (k)
                        bucket_list += ",";
                    bucket_list += AnsiString::numberOf(bucket_drafts[static_cast<int>(k)].capacity);
                    bucket_list += "x";
                    bucket_list += AnsiString::numberOf(bucket_drafts[static_cast<int>(k)].geometry_id);
                }

                MLogInfoF(ECSRender,"[T5][BUCKETS] 批={} items={} 桶={} [{}] 档={} 组大小={}",
                         batch_name, uint32_t(b->items.size()), bucket_total,
                         bucket_list.c_str(), topology, group_size);
            }

            pending[pending_count].batch        = b;
            pending[pending_count].bucket_first = bucket_first;
            pending[pending_count].bucket_count = bucket_total;
            pending[pending_count].inst_base    = inst_base;
            pending[pending_count].inst_rows    = row_cursor - inst_base;
            ++pending_count;
        }

        if (pending_count == 0)
        {
            if (tags)
                gpu_cull->EndBatchLayout(pass_index, 0);   // 无接管批 ⇒ 本 pass 批数=0
            if (s_takeover_trace)
                MLogInfoF(ECSRender,"[T3i][TRACE] 世界={} frame={} pass={} 出口=pending0 几何批={} 辖批={} items={} arena_rows={}",
                         world ? world->GetName().c_str() : "<null>",
                         world ? world->Runner().GetFrameIndex() : 0u, (world && world->Runner().PassScope().IsShadowPass()) ? 1u : 0u, "pending0",
                         geometry_batches, pending_count, total_items, row_cursor);
            return;
        }

        // ⚠ 原两条定帧护栏已删（「IsDispatchSettled = 派发攒满 2 帧」与「槽首写不接管」），
        // 依据 = 它们是 **T3g/T4c-ini「不接管则退 CPU 账」时代的遗迹**：
        //   · T3i 起相位序为 RenderBatch(guard 写布局) → RenderFrameSync(cull 派发读布局)
        //     → RenderSubmit(绘制读计数)，**全部同帧闭环** ⇒ "布局必须此前某帧已被派发
        //     看过"不成立；垃圾布局的风险由 T4c-ini 建缓冲即填初值兜底
        //     （capacity==0 ⇒ shader 跳过该 pass，与未接管同口径）。
        //   · A6-d/T4c4 删净 CPU 账后，"本帧不接管"不再是退路而是**整批不画** ⇒
        //     旧护栏把"只渲染一次的离屏世界"（RTT 的 RenderToTexture/ColorDepth 走
        //     RenderOnce）永久锁死在 undsettled ⇒ 离屏 cmd 只剩 Begin/End。
        // 保留响亮出口：BeginBatchTagWrite 失败（资源问题）与逐批 guard 拒绝。

        // 分区/标签落设备（batch_count = 本 pass 的**素材桶**总数，T5 起语义变更）
        if (!gpu_cull->EndBatchLayout(pass_index, next_index))
            return;

        // 接管逐批（原 T4c-ini-2「槽首写不接管」已删，依据见上方护栏删除注释）。
        const uint32_t engaged =
            ApplyPendingGPUCullOverrides(gpu_cull.get(), pending, pending_count, pass_index);

        if (engaged == 0)
            return;

        // 记账：任一批接管 ⇒ 本帧"接管中"；**全部**含几何批接管 ⇒ "全量接管"。
        // 只有全量才允许跳过 CPU 剔除（RunCulling 读上一帧结果）：部分接管时
        // CPU-driven 批仍需 CPU 剔除，否则它们会退化成"全项提交"。
        gpu_cull_override_frame_ = gpu_cull_override_eval_frame_;

        if (engaged == geometry_batches)
            gpu_cull_full_frame_ = gpu_cull_override_eval_frame_;

        // 正向判据日志（一次性）：证明"绘制真走 gather 表"（T4b 起已无 CPU 账可退，
        // 本日志仍是"接管真发生"的正面证据）。逐桶计数由台架在 cull 之后读。
        if (s_takeover_trace)
            MLogInfoF(ECSRender,"[T5][TRACE] 世界={} frame={} pass={} 出口=ok 槽={} 几何批={} 辖批={} 桶={} items={} arena_rows={} 标签项={}（应 == items）",
                     world ? world->GetName().c_str() : "<null>",
                     world ? world->Runner().GetFrameIndex() : 0u, (world && world->Runner().PassScope().IsShadowPass()) ? 1u : 0u,
                     0u, geometry_batches,
                     pending_count, next_index, total_items, row_cursor, tagged_items);

        if (!gpu_cull_engaged_logged_)
        {
            gpu_cull_engaged_logged_ = true;
            MLogInfoF(ECSRender,"[T5] GPU cull instanced draw ENGAGED: 世界={} batches={}/{} buckets={} items={} arena_rows={}（实例化：每条命令承载整桶实例）",
                     world ? world->GetName().c_str() : "<null>",
                     engaged, geometry_batches, next_index, total_items, row_cursor);
        }
    }

    void RenderBatchPipeline::FinalizeBatches()
    {

        if (!world)
            return;

        auto& cache = world->Runner().FrameCache();

        // T3f-2（形态 B）：接管判定先于任何 FinalizeBatch —— hook 成功 ⇒ 批带上
        // `gpu_driven_override`，后续 sort/ensure/build/write 走既有 GPU-Driven 跳过契约；
        // 失败 ⇒ hook 内部把批复位回 CPU 模式（幂等，防上一帧接管残留把本帧带进
        // "CPU 路径被跳、指针却指着 GPU 表"的坏帧）。
        TryApplyGPUCullOverride();

        for (auto& pair : cache.materialBatches)
        {
            if (pair.second)
                FinalizeBatch(*pair.second);
        }

        // P1：把「本帧 GPU 剔除是否真的接管」记进失效台帐，供**下一帧**的资格判定使用。
        // 必须放在 FinalizeBatch 之后：接管结果由 FinalizeBatch 定型。
        // 判据取实际结果而非请求：只要有任一批仍是 CPU 模式，就说明本帧批布局
        // 依赖 CPU 账，下一帧不可假设它稳定。
#if ULRE_ENABLE_DEBUG_BRIDGE
        if (world && world->Runner().IsMainFrameTopologyPass())
        {
            bool all_engaged = false;

            for (const auto& pair : cache.materialBatches)
            {
                if (!pair.second || pair.second->items.empty())
                    continue;
                all_engaged = true;
                if (!pair.second->gpu_driven_override)
                {
                    all_engaged = false;
                    break;
                }
            }

            world->Runner().GetMainFrameTopology().Ledger().ObserveGPUCullEngaged(all_engaged);
        }

        // P2：主帧拓扑快照 —— 构建 + 对拍，**不改变任何绘制结果**。
        //
        // 位置：批阶段尾部（`FinalizeBatch` 之后）。理由：
        //   · 成员集合（`materialBatches` / `items`）已定型；
        //   · 跳过判据所需的「GPU 剔除是否接管」也已定型（上一行）。
        // 只读 `cache`：不写字段、不搬指针、不清批。
        //
        // `IsMainFrameTopologyPass()` 与 P1 的资格谓词一致：阴影 pass 与移动性过滤
        // pass 共用同一份 `RenderFrameCache`，成员集合天然不同 ⇒ 不参与主帧快照。
        uint32_t batched_item_count = 0;
        uint32_t valid_batch_count = 0;
        for (const auto &pair : cache.materialBatches)
        {
            if (pair.second && !pair.second->items.empty())
            {
                batched_item_count += static_cast<uint32_t>(pair.second->items.size());
                ++valid_batch_count;
            }
        }

        if (world && world->Runner().GetMainFrameTopology().IsSnapshotEnabled() && world->Runner().IsMainFrameTopologyPass())
        {
            if (cache.is_collect_steady && !cache.has_pending_resources)
            {
                world->Runner().GetMainFrameTopology().Snapshot().BuildFromCache(
                    cache,
                    world->Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(),
                    cache.frame_serial);
            }
            else
            {
                world->Runner().GetMainFrameTopology().Snapshot().Invalidate();
            }
        }

        if (world && world->Runner().IsMainFrameTopologyPass())
        {
            hgl::render::vulkan::FrameDebugger::PipelineInspectionSnapshot snapshot{};
            snapshot.valid = true;
            snapshot.world_id = world->Runner().GetRenderDiagnosticWorldID();
            snapshot.frame_serial = cache.frame_serial;
            snapshot.collect_available = true;
            snapshot.collect_complete = !cache.fast_path_engaged;
            snapshot.batch_available = true;
            snapshot.scene_primitives = cache.scene_primitives;
            snapshot.passed_can_render = cache.passed_can_render;
            snapshot.collect_candidates = cache.collect_candidates;
            snapshot.collected_items = static_cast<uint32_t>(cache.renderItems.size());
            snapshot.batched_items = batched_item_count;
            snapshot.batch_count = valid_batch_count;
            snapshot.gpu_draw_count = 0;
            snapshot.gpu_draw_count_available = false;

            snapshot.fast_path_engaged = cache.fast_path_engaged;
            snapshot.last_collect_steady = cache.is_collect_steady;
            snapshot.has_pending_resources = cache.has_pending_resources;

            const auto &topo_snap = world->Runner().GetMainFrameTopology().Snapshot();
            snapshot.snapshot_ready = topo_snap.IsReady();
            snapshot.snapshot_topology_rev = topo_snap.GetTopologyRevision();
            snapshot.world_topology_rev = world->Runner().GetMainFrameTopology().Ledger().GetTopologyRevision();
            snapshot.snapshot_item_count = topo_snap.GetItemCount();

            snapshot.dropped_invisible = cache.dropped_invisible;
            snapshot.dropped_no_owner = cache.dropped_no_owner;
            snapshot.dropped_no_transform = cache.dropped_no_transform;
            snapshot.dropped_mobility = cache.dropped_mobility;
            snapshot.dropped_other = cache.dropped_other;
            snapshot.pending_material_resources = cache.pending_material_resources;
            snapshot.pending_geometry_resources = cache.pending_geometry_resources;

            snapshot.drop_sample_count = cache.drop_sample_count;
            snapshot.drop_sample_truncated = cache.drop_sample_truncated;
            for (uint32_t i = 0; i < cache.drop_sample_count; ++i)
            {
                memcpy(&snapshot.drop_samples[i], &cache.drop_samples[i], sizeof(snapshot.drop_samples[i]));
            }

            snapshot.trace_sample_count = cache.trace_sample_count;
            snapshot.trace_sample_truncated = cache.trace_sample_truncated;
            for(uint32_t i=0;i<cache.trace_sample_count;++i)
                memcpy(&snapshot.trace_samples[i],&cache.trace_samples[i],sizeof(snapshot.trace_samples[i]));

            uint32_t batch_index=0;
            for(const auto &pair:cache.materialBatches)
            {
                const MaterialBatch *batch=pair.second.get();
                if(!batch||batch->items.empty())
                    continue;
                for(const RenderItem *item:batch->items)
                {
                    if(!item)
                        continue;
                    const EntityID entity_id=item->GetEntityID();
                    for(uint32_t sample_index=0;sample_index<snapshot.trace_sample_count;++sample_index)
                    {
                        auto &sample=snapshot.trace_samples[sample_index];
                        if(sample.entity_id==entity_id.index
                           && sample.generation==entity_id.generation
                           && ::strcmp(sample.collect_status,"collected")==0)
                        {
                            sample.batch_index=batch_index;
                            ::memcpy(sample.batch_status,"batched",8);
                            break;
                        }
                    }
                }
                ++batch_index;
            }
            for(uint32_t sample_index=0;sample_index<snapshot.trace_sample_count;++sample_index)
            {
                auto &sample=snapshot.trace_samples[sample_index];
                if(::strcmp(sample.collect_status,"collected")==0
                   &&::strcmp(sample.batch_status,"unknown")==0)
                {
                    ::memcpy(sample.batch_status,"filtered",9);
                    ::memcpy(sample.batch_reason,"not_in_batch",13);
                }
            }

#if ULRE_ENABLE_PROFILING
            snapshot.scene_prepass_us = FrameProfiler::GetUs(FrameProfileSlot::ScenePrePass);
            snapshot.pre_begin_frame_us = FrameProfiler::GetUs(FrameProfileSlot::PreBeginFrame);
            snapshot.transform_submit_us = FrameProfiler::GetUs(FrameProfileSlot::TransformSubmit);
            snapshot.camera_publish_us = FrameProfiler::GetUs(FrameProfileSlot::CameraPublish);
            snapshot.collect_phase_us = FrameProfiler::GetUs(FrameProfileSlot::CollectPhase);
            snapshot.collect_cache_replay_us = FrameProfiler::GetUs(FrameProfileSlot::CollectCacheReplay);
            snapshot.sync_world_addresses_us = FrameProfiler::GetUs(FrameProfileSlot::SyncWorldAddresses);
            snapshot.batch_phase_us = FrameProfiler::GetUs(FrameProfileSlot::BatchPhase);
            snapshot.buffer_commit_us = FrameProfiler::GetUs(FrameProfileSlot::BufferCommit);
            snapshot.buffer_upload_us = FrameProfiler::GetUs(FrameProfileSlot::BufferUpload);
            snapshot.frame_sync_us = FrameProfiler::GetUs(FrameProfileSlot::FrameSync);
            snapshot.draw_record_us = FrameProfiler::GetUs(FrameProfileSlot::DrawRecord);
            snapshot.submit_present_us = FrameProfiler::GetUs(FrameProfileSlot::SubmitPresent);
            snapshot.vram_readback_count = cache.vram_readback_count;
            snapshot.vram_readback_collect = cache.vram_readback_collect;
            snapshot.vram_readback_batch = cache.vram_readback_batch;
            snapshot.vram_readback_other = cache.vram_readback_other;
#endif

            hgl::render::vulkan::FrameDebugger::HoldPipelineInspection(snapshot);

#if ULRE_ENABLE_PROFILING
            hgl::render::vulkan::FrameDebugger::CpuProfileSnapshot cpu_profile;
            cpu_profile.valid = true;
            cpu_profile.frame_time_us = FrameProfiler::SumUs();
            cpu_profile.scene_prepass_us = snapshot.scene_prepass_us;
            cpu_profile.acquire_swapchain_us = FrameProfiler::GetUs(FrameProfileSlot::AcquireSwapchain);
            cpu_profile.pre_begin_frame_us = snapshot.pre_begin_frame_us;
            cpu_profile.render_core_begin_us = FrameProfiler::GetUs(FrameProfileSlot::RenderCoreBegin);
            cpu_profile.transform_submit_us = snapshot.transform_submit_us;
            cpu_profile.camera_publish_us = snapshot.camera_publish_us;
            cpu_profile.collect_phase_us = snapshot.collect_phase_us;
            cpu_profile.collect_cache_replay_us = snapshot.collect_cache_replay_us;
            cpu_profile.collect_main_loop_us = FrameProfiler::GetUs(FrameProfileSlot::CollectMainLoop);
            cpu_profile.sync_world_addresses_us = snapshot.sync_world_addresses_us;
            cpu_profile.batch_phase_us = snapshot.batch_phase_us;
            cpu_profile.buffer_commit_us = snapshot.buffer_commit_us;
            cpu_profile.buffer_upload_us = snapshot.buffer_upload_us;
            cpu_profile.frame_sync_us = snapshot.frame_sync_us;
            cpu_profile.begin_render_pass_us = FrameProfiler::GetUs(FrameProfileSlot::BeginRenderPass);
            cpu_profile.draw_record_us = snapshot.draw_record_us;
            cpu_profile.end_frame_us = FrameProfiler::GetUs(FrameProfileSlot::EndFrame);
            cpu_profile.submit_present_us = snapshot.submit_present_us;
            cpu_profile.app_tick_us = FrameProfiler::GetUs(FrameProfileSlot::AppTick);
            cpu_profile.collect_items = cache.collected_items;
            cpu_profile.vram_readback_count = cache.vram_readback_count;
            cpu_profile.vram_readback_collect = cache.vram_readback_collect;
            cpu_profile.vram_readback_batch = cache.vram_readback_batch;
            cpu_profile.vram_readback_other = cache.vram_readback_other;
            hgl::render::vulkan::FrameDebugger::SetCpuProfile(cpu_profile);
#endif
        }
#endif

        // 桶组（几何批）数已在上方逐批用 `FrameProfiler::Count` 累加。此处不再重复统计。

    }
}