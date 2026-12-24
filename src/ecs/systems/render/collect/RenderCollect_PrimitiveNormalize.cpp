#include <hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include "RenderCollectInternal.h"

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/support/material/ModelTemplateBuilder.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/ecs/support/material/MaterialVariantTable.h>
#include <hgl/ecs/support/pipeline/RenderStrategyParity.h>
#include <hgl/ecs/support/pipeline/RenderResource.h>
#include <hgl/ecs/support/storage/FrameProfiler.h>
#include <hgl/ecs/core/render/ModelTemplateRenderItem.h>
#include <hgl/ecs/core/render/PrimitiveRenderItem.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/ShadowProxy.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/graph/CameraInfo.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/mesh/GeometryDataBuffer.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/render/RenderContext.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/vulkan/RenderHealthLedger.h>
#endif
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl::ecs
{
    using namespace hgl::ecs::detail::render_collect;

    namespace
    {
        bool SyncTemplatePartMaterialFacts(
            ECSContext *world,
            const uint32_t template_id,
            const uint32_t group_index,
            const MaterialRuntimeRow *runtime_row)
        {
            if (!world || !runtime_row)
                return false;

            scene::GraphicsContext *graphics =
                world->Environment().GetGraphicsContext();
            scene::GlobalSSBOBufferRegistry *registry =
                graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
            if (!registry)
                return false;

            const scene::ssbo::ModelTemplateRow *template_row =
                registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                    scene::GlobalSSBOType::ModelTemplatePool, template_id);
            if (!template_row)
                return false;

            const uint32_t material_id =
                runtime_row->data_index_row == uint32_t(-1)
                    ? 0u : runtime_row->data_index_row;
            const uint32_t texture_id =
                runtime_row->material_texture_configuration.IsValid()
                    ? runtime_row->material_texture_configuration.row_index
                    : 0u;

            uint32_t reads = 0;
            for (uint32_t part_index = 0;
                 part_index < template_row->part_count;
                 ++part_index)
            {
                const scene::ssbo::ModelPartRow *part =
                    registry->GetTypedRow<scene::ssbo::ModelPartRow>(
                        scene::GlobalSSBOType::ModelPartPool,
                        template_row->part_offset + part_index);
                ++reads;
                if (!part
                    || part->shading_group != group_index
                    || (part->part_flags & scene::ssbo::kModelPartFlagHasMaterial) == 0u
                    || (part->material_id == material_id
                        && part->texture_id == texture_id))
                    continue;

                scene::ssbo::ModelPartRow updated = *part;
                updated.material_id = material_id;
                updated.texture_id = texture_id;
                if (!registry->Write(
                        scene::GlobalSSBOType::ModelPartPool,
                        template_row->part_offset + part_index,
                        updated))
                {
                    MLogErrorF(ECSRenderSystems,"模板部件材质行回填失败 template={} part={}",
                              template_id, part_index);
                    return false;
                }
            }

            if (reads > 0)
            {
                world->Runner().FrameCache().vram_readback_count += reads;
                world->Runner().FrameCache().vram_readback_collect += reads;
#if ULRE_ENABLE_DEBUG_BRIDGE
                ::hgl::render::vulkan::RenderHealthLedger::ReportVRAMReadback("CollectPhase", reads, "ModelPartRow PCIe read");
#endif
            }

            return true;
        }
    }

    bool RenderCollectSystem::EnsurePrimitiveModelTemplate(Entity *entity)
    {
        if (!world || !entity)
            return false;

        auto *ref = entity->GetComponent<GPUModelRefComponent>();
        const auto *batch_comp = entity->GetComponent<GPUInstancedModelBatchComponent>();
        auto *mat_table = world->RenderData().TemplateMaterials();
        auto *gc = world->Environment().GetGraphicsContext();
        auto *registry = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;

        // 分支 1：实体本身已经拥有合法的模型模板 ID（例如通过 RegisterModelTemplate 注册的多部件模板）。
        // GPU 批次载体没有 GPUModelRefComponent，但同样共享一个已注册模板的材质绑定；
        // 其运行期材质行必须在首次收集前物化，否则纹理/行引用尚未发布会导致绘制读空。
        const uint32_t template_id = (ref && !ref->IsAutomaticallyNormalized())
            ? ref->GetTemplateID()
            : ((!ref && batch_comp && batch_comp->template_id != 0u
                && batch_comp->GetInstanceCount() > 0u)
                    ? batch_comp->template_id : scene::ssbo::kInvalidModelTemplateID);
        if (template_id != scene::ssbo::kInvalidModelTemplateID)
        {
            if (auto *binding = mat_table ? mat_table->FindBinding(template_id) : nullptr)
            {
                if (binding->uses_instance_material && ref && !ref->IsAutomaticallyNormalized()
                 && !entity->GetComponent<GPUInstancedModelBatchComponent>())
                {
                    MaterialRuntimeSlot &host_slot =
                        world->RenderData().GetOrCreateMaterialRuntimeSlot(entity->GetEntityID());
                    if (!EnsureForwardProgram(entity, host_slot))
                        return false;
                    auto *runtime = GetRuntimeTable(world);
                    const MaterialRuntimeRow *host_row =
                        runtime ? runtime->Get(host_slot.row) : nullptr;
                    if (!host_row)
                        return false;
                    if (host_slot.runtime_dirty || !host_slot.valid
                     || host_slot.last_materialize_epoch != materialization.Epoch())
                    {
                        if (!MaterializeRecipeRowsForPrimitive(entity, host_slot))
                            return false;
                        host_slot.valid = true;
                    }
                }
                auto *runtime = GetRuntimeTable(world);
                for (int g = 0; g < binding->groups.GetCount(); ++g)
                {
                    const auto id = binding->groups[g].runtime_row;
                    auto *row = runtime ? runtime->GetMutable(id) : nullptr;
                    if (!row || materialization.IsTemplateTextureRefreshed(id))
                        continue;

                    const bool needs_materialization =
                        !row->cached_effective_recipe.textures.empty()
                        || row->material_ssbo_binding.IsValid();
                    if (!needs_materialization)
                        continue;

                    if (!EnsureTemplateGroupProgram(
                            world, world->RenderData().Variants(), runtime,
                            id, false, binding->groups[g].primitive_type,
                            binding->groups[g].vertex_format, false, nullptr,
                            entity->GetEntityID(), template_id,
                            static_cast<uint32_t>(g)))
                        return false;

                    const auto old_hash = row->material_texture_configuration_hash;
                    MaterialRuntimeSlot slot;
                    slot.row = id;
                    if (!MaterializeRecipeRowsForPrimitive(entity, slot))
                        return false;
                    materialization.MarkTemplateTextureRefreshed(id);
                    if (old_hash != row->material_texture_configuration_hash)
                        world->MarkTopologyChanged(TopologyChange::MaterialBinding);
                }
                for (int g = 0; binding->owns_gpu_rows && g < binding->groups.GetCount(); ++g)
                {
                    auto &grp = binding->groups[g];
                    const MaterialRuntimeRow *row =
                        runtime ? runtime->Get(grp.runtime_row) : nullptr;
                    if (!row)
                        continue;

                    const uint32_t target_material_id =
                        row->data_index_row == uint32_t(-1)
                            ? 0u : row->data_index_row;
                    const uint32_t target_texture_id =
                        row->material_texture_configuration.IsValid()
                            ? row->material_texture_configuration.row_index
                            : 0u;

                    if (grp.synced_material_id == target_material_id
                     && grp.synced_texture_id == target_texture_id)
                        continue;

                    if (!SyncTemplatePartMaterialFacts(
                            world, template_id,
                            static_cast<uint32_t>(g), row))
                        return false;

                    grp.synced_material_id = target_material_id;
                    grp.synced_texture_id = target_texture_id;
                }
                return true;
            }

            // GPU 批次载体只消费已注册模板绑定；缺绑定必须 fail-closed，不能改写批次模板行号。
            if (!ref)
                return false;

            // 模板已在 GPU SSBO 中注册，但尚未在 ModelTemplateMaterialTable 中注册渲染绑定（如 GPUModelChessboard 示例）。
            // 绝不能改写其实体模板 ID，而应就地为该已有模板自动补齐 Shading Group 渲染绑定。
            if (!registry || !mat_table)
                return false;

            const auto *tpl_row = registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                scene::GlobalSSBOType::ModelTemplatePool, template_id);
            if (!tpl_row || tpl_row->part_count == 0 || tpl_row->part_offset == 0)
                return false;

            MaterialRuntimeSlot &material_slot = world->RenderData().GetOrCreateMaterialRuntimeSlot(entity->GetEntityID());
            if (!EnsureForwardProgram(entity, material_slot))
                return false;

            MaterialRuntimeTable *runtime_table = GetRuntimeTable(world);
            const MaterialRuntimeRow *material_for_item = runtime_table ? runtime_table->Get(material_slot.row) : nullptr;
            if (!material_for_item)
                return false;

            if (material_slot.runtime_dirty || !material_slot.valid
             || material_slot.last_materialize_epoch != materialization.Epoch())
            {
                if (!MaterializeRecipeRowsForPrimitive(entity, material_slot))
                    return false;
                material_slot.valid = true;
            }

            TemplateRenderBinding binding;
            binding.template_id = template_id;
            // 携带实体持有的权威代际身份（SetTemplateBinding 时捕获），登记时据此 fail-closed。
            binding.template_handle = ref->GetTemplateHandle();
            if (material_slot.row != INVALID_MATERIAL_RUNTIME_ROW_ID)
                binding.owned_part_rows.Add(material_slot.row);

            const uint32_t shading_group_count = (tpl_row->shading_group_count != 0) ? tpl_row->shading_group_count : 1u;
            const uint32_t b_count = tpl_row->part_bucket_count;

            for (uint32_t g = 0; g < shading_group_count; ++g)
            {
                TemplateShadingGroupDesc grp;
                grp.runtime_row = material_slot.row;
                grp.casts_shadow = CanCastShadow(entity);
                grp.primitive_type = ::hgl::render::PrimitiveType::Triangles;
                grp.vertex_format = nullptr;

                ValueArray<uint32_t> slot_geo;
                ValueArray<uint32_t> slot_cnt;
                ValueArray<uint32_t> slot_meshlet_counts;
                if (b_count > 0)
                {
                    slot_geo.Resize(static_cast<int>(b_count));
                    slot_cnt.Resize(static_cast<int>(b_count));
                    slot_meshlet_counts.Resize(static_cast<int>(b_count));
                    for (uint32_t b = 0; b < b_count; ++b)
                    {
                        slot_geo[b] = 0u;
                        slot_cnt[b] = 0u;
                        slot_meshlet_counts[b] = 0u;
                    }

                    for (uint32_t p = 0; p < tpl_row->part_count; ++p)
                    {
                        const auto *part = registry->GetTypedRow<scene::ssbo::ModelPartRow>(
                            scene::GlobalSSBOType::ModelPartPool, tpl_row->part_offset + p);
                        if (!part || part->geometry_id == 0 || part->bucket_slot >= b_count)
                            continue;
                        if (shading_group_count > 1 && part->shading_group != g)
                            continue;

                        slot_geo[part->bucket_slot] = part->geometry_id;
                        slot_cnt[part->bucket_slot]++;
                        slot_meshlet_counts[part->bucket_slot] = part->meshlet_count;
                    }
                }

                grp.slot_geometry = slot_geo;
                grp.slot_count = slot_cnt;
                grp.slot_meshlet_counts = slot_meshlet_counts;

                GetPrimitiveProgramBuildInputs(
                    entity, grp.primitive_type, grp.vertex_format);
                const scene::GeometryVertexFormat *resolved_vertex_format = nullptr;
                if (ResolveTemplateGroupBuildInputs(
                        world, grp.slot_geometry, resolved_vertex_format))
                {
                    grp.vertex_format = resolved_vertex_format;
                }
                binding.groups.Add(grp);
            }

            world->Runner().FrameCache().vram_readback_count += (1 + tpl_row->part_count);
            world->Runner().FrameCache().vram_readback_collect += (1 + tpl_row->part_count);
#if ULRE_ENABLE_DEBUG_BRIDGE
            ::hgl::render::vulkan::RenderHealthLedger::ReportVRAMReadback("CollectPhase", 1 + tpl_row->part_count, "EnsurePrimitiveModelTemplate ModelPartRow PCIe read");
#endif

            return mat_table->RegisterBinding(binding);
        }

        return EnsureAutomaticPrimitiveTemplate(entity, ref);
    }

    bool RenderCollectSystem::EnsureAutomaticPrimitiveTemplate(Entity *entity, GPUModelRefComponent *ref)
    {
        auto *gc = world->Environment().GetGraphicsContext();
        auto *registry = gc ? gc->GetGlobalSSBOBufferRegistry() : nullptr;

        // 单图元实体按自身材质 slot 物化，并共享几何模板。
        // 统一借用真实几何（含无 GeometryData 的 Spline 源），补行并复读发布行号。
        // 借用视图活到函数尾；BuildSinglePrimitiveModelTemplate 同步消费模板行。
        const auto prim_view = BorrowPrimitiveAssetForResolution(entity);
        const scene::PrimitiveAsset *prim_asset = prim_view.Get();
        scene::Geometry *geo = prim_asset ? prim_asset->GetGeometry() : nullptr;
        if (!geo || !registry)
            return false;
        uint32_t geometry_id = 0u;
        if (!EnsureBorrowedGeometryRowReady(world, prim_asset, geometry_id)
            || geometry_id == 0u)
        {
            MLogWarningF(ECSRenderSystems,"[RenderCollectSystem] 几何行未就位，等待下次收集重试：owner={}",
                         GetOwnerName(entity));
            return false;
        }

        MaterialRuntimeSlot &material_slot = world->RenderData().GetOrCreateMaterialRuntimeSlot(entity->GetEntityID());
        if (!EnsureForwardProgram(entity, material_slot))
            return false;

        MaterialRuntimeTable *runtime_table = GetRuntimeTable(world);
        const MaterialRuntimeRow *material_for_item = runtime_table ? runtime_table->Get(material_slot.row) : nullptr;
        if (!material_for_item)
            return false;

        if (material_slot.runtime_dirty || !material_slot.valid
         || material_slot.last_materialize_epoch != materialization.Epoch())
        {
            if (!MaterializeRecipeRowsForPrimitive(entity, material_slot))
                return false;
            material_slot.valid = true;
            material_for_item = runtime_table ? runtime_table->Get(material_slot.row) : nullptr;
            if (!material_for_item)
                return false;
        }

        SinglePrimitiveModelTemplateDesc tmpl_desc;
        tmpl_desc.material_input.runtime_row = material_slot.row;
        tmpl_desc.material_input.material_id = (material_for_item->data_index_row != uint32_t(-1))
            ? material_for_item->data_index_row : 0u;
        tmpl_desc.material_input.texture_id = material_for_item->material_texture_configuration.IsValid()
            ? material_for_item->material_texture_configuration.row_index : 0u;
        tmpl_desc.can_cast_shadow = CanCastShadow(entity);
        tmpl_desc.is_opaque = true;

        const uint32_t auto_template_id = BuildSinglePrimitiveModelTemplate(
            registry, world, prim_asset, tmpl_desc);

        if (auto_template_id == scene::ssbo::kInvalidModelTemplateID)
            return false;

        if (!ref)
            ref = entity->AddComponent<GPUModelRefComponent>();
        if (ref)
        {
            ref->SetTemplateBinding(auto_template_id, true);
        }

        return true;
    }

    // D9：阴影 pass 跳过/失败路径的统一收敛入口（见头文件注释）。
    // reason 包含: "masked caster runtime rows not ready" 等
    bool RenderCollectSystem::AdvanceShadowRetry(
        MaterialRuntimeSlot &slot,
        const char *reason,
        Entity *primitive_comp)
    {
        // A4：计数归**每实例 slot**（该实例在阴影 pass 上的连续跳过帧数）。
        // A3 曾把它记在共享变体记录上——同键的健康兄弟每帧复位，会持续清零失败者的
        // 计数，掩盖 D9 的 masked 失败告警/降频（只影响诊断，不影响渲染）；迁到每实例
        // 侧后各实例独立收敛。
        //
        // 归属判定与 A3 同口径：只有"该实例已经挂上共享行、且阴影变体已登记"才算有
        // 可记账的位置（解析还没走到算键的地方，例如 graphics 缺失时——那类失败本身
        // 已逐帧有独立告警，见 EnsureShadowCasterProgram）。
        const MaterialRuntimeTable *runtime_table = GetRuntimeTable(world);
        const MaterialRuntimeRow *row = runtime_table ? runtime_table->Get(slot.row) : nullptr;
        if (!row || row->shadow_variant == INVALID_MATERIAL_VARIANT_ID)
            return false;

        const uint32_t retries = ++slot.shadow_retry_frames;
        const char *const name = GetOwnerName(primitive_comp);

        if (retries == 1)
        {
            MLogWarningF(ECSRenderSystems,"[RenderCollectSystem] shadow pass skip for '{}': {} -- caster excluded from this frame's depth map; static cascade revision is bumped every frame for the first {} frames to converge",
                        name, reason, kShadowRetryFullBumpFrames);
        }
        else if (retries == kShadowRetryFullBumpFrames + 1)
        {
            MLogErrorF(ECSRenderSystems,"[RenderCollectSystem] shadow pass skip for '{}' persisted {} frames ({}) -- throttling static cascade redraw to once every {} frames; this caster's shadow stays missing meanwhile (check the forward materialization chain)",
                      name, kShadowRetryFullBumpFrames, reason, kShadowRetryBumpPeriod);
        }

        return retries <= kShadowRetryFullBumpFrames
            || (retries % kShadowRetryBumpPeriod) == 0;
    }


}//namespace hgl::ecs
