#include<hgl/log/LogModules.h>
#include <hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include "RenderCollectInternal.h"
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include <hgl/ecs/core/render/ModelTemplateRenderItem.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/ecs/support/material/MaterialVariantTable.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/render/vulkan/VKRenderPass.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <cstring>

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/mtl/MaterialResolver.h>



namespace hgl::ecs
{
    using namespace hgl::ecs::detail::render_collect;

    bool RenderCollectSystem::CollectTemplateCarrier(Entity *entity,
                                                      const TransformAccessor &transform,
                                                      size_t &added,
                                                      bool &any_material_work,
                                                      uint64_t &shadow_pass_idsum)
    {
        const auto *model_ref = entity->GetComponent<GPUModelRefComponent>();
        const auto *model_batch = model_ref ? nullptr
            : entity->GetComponent<GPUInstancedModelBatchComponent>();
        const uint32_t carrier_template_id = model_ref ? model_ref->GetTemplateID()
            : (model_batch && model_batch->GetInstanceCount() > 0u ? model_batch->template_id : 0u);
        if (carrier_template_id == 0u
         || carrier_template_id == scene::ssbo::kInvalidModelTemplateID)
            return false;

        auto &cache = world->Runner().FrameCache();
        const EntityID entity_id = entity->GetEntityID();
        const char *entity_name = GetOwnerName(entity);
        auto *trace = cache.GetOrCreateTrace(entity_name, entity_id.index, entity_id.generation);
        const auto *template_table = world->RenderData().TemplateMaterials();
        const auto *binding = template_table ? template_table->FindBinding(carrier_template_id) : nullptr;
        if (!binding || binding->groups.IsEmpty())
        {
            any_material_work = true;
            cache.RecordDrop(entity_name, entity_id.index, "RenderCollect", "NoTemplateBinding",
                             "Model template has no render binding");
            return true;
        }

        const bool shadow_pass = world->Runner().PassScope().IsShadowPass();
        auto *render_target = world->Environment().GetRenderTarget();
        auto *render_pass = render_target ? render_target->GetRenderPass() : nullptr;
        auto *graphics_context = world->Environment().GetGraphicsContext();
        auto *pass_manager = graphics_context ? graphics_context->GetRenderPassManager() : nullptr;
        MaterialRuntimeTable *runtime_table = GetRuntimeTable(world);
        MaterialVariantTable *variant_table = world->RenderData().Variants();
        const uint32_t pass_index = shadow_pass ? 1u : 0u;

        const bool auto_normalized = model_ref && model_ref->IsAutomaticallyNormalized();
        // A managed instance-material template on a plain model carrier takes its
        // material runtime row from the host entity instead of the binding group.
        const bool host_instance_material = binding->uses_instance_material
            && !auto_normalized && !model_batch;
        const MaterialRuntimeSlot *instance_slot =
            (auto_normalized || host_instance_material)
                ? world->RenderData().GetMaterialRuntimeSlot(entity_id) : nullptr;
        MaterialRuntimeRowID active_row_id = INVALID_MATERIAL_RUNTIME_ROW_ID;
        if (auto_normalized)
        {
            if (instance_slot && instance_slot->valid)
                active_row_id = instance_slot->row;
        }
        else if (model_batch && model_batch->material_runtime_row != 0xFFFFFFFFu)
            active_row_id = model_batch->material_runtime_row;
        else if (host_instance_material)
        {
            if (instance_slot && instance_slot->valid)
                active_row_id = instance_slot->row;
        }
        else
            active_row_id = binding->groups[0].runtime_row;

        const MaterialRuntimeRow *fact_row = runtime_table ? runtime_table->Get(active_row_id) : nullptr;
        uint32_t material_id;
        uint32_t texture_id;
        ResolveMaterialFacts(world, entity_id, fact_row, material_id, texture_id);
        PublishPrimitiveFacts(entity_id, transform.GetID(), 0u, material_id, texture_id, pass_index, nullptr);

        uint32_t collected_groups = 0;
        bool group_failed = false;
        auto drop_group = [&](uint32_t group, const char *reason, const char *message)
        {
            group_failed = true;
            any_material_work = true;
            ++cache.dropped_other;
            cache.RecordDrop(entity_name, entity_id.index, "RenderCollect", reason, message);
            LogWarningF("Model template group skipped: owner={} template={} group={} reason={}",
                       entity_name, carrier_template_id, group, reason);
            if (trace)
                ::strncpy(trace->collect_reason, reason, sizeof(trace->collect_reason) - 1);
        };

        for (uint32_t g = 0; g < static_cast<uint32_t>(binding->groups.GetCount()); ++g)
        {
            const TemplateShadingGroupDesc &grp_desc = binding->groups[g];
            if (shadow_pass && !grp_desc.casts_shadow)
                continue;

            const MaterialRuntimeRowID row_id = (auto_normalized
                || host_instance_material
                || (model_batch && model_batch->material_runtime_row != 0xFFFFFFFFu))
                ? active_row_id : grp_desc.runtime_row;
            const MaterialRuntimeRow *row = runtime_table ? runtime_table->Get(row_id) : nullptr;
            if (!row)
            {
                drop_group(g, "MissingMaterialRuntimeRow", "Template group material runtime row is unavailable");
                continue;
            }

            ::hgl::render::PrimitiveType primitive_type;
            const scene::GeometryVertexFormat *vertex_format = grp_desc.vertex_format;
            if (!ResolveTemplateGroupBuildInputs(
                    world, grp_desc.slot_geometry, vertex_format))
                GetPrimitiveProgramBuildInputs(entity, primitive_type, vertex_format);
            bool use_meshlet_task_pipeline = false;
            if (!shadow_pass
                && grp_desc.primitive_type == ::hgl::render::PrimitiveType::Triangles)
                use_meshlet_task_pipeline = grp_desc.HasCompleteMeshletData();
            const bool complement_dither = !shadow_pass
                && ((model_ref && model_ref->crossfade_dither_active)
                 || (model_batch && model_batch->enable_dither_crossfade && model_batch->GetInstanceCount() > 0u));

            ::hgl::mtl::MaterialRecipe effective_recipe{};
            if (!shadow_pass)
            {
                effective_recipe = row->cached_effective_recipe;
                if (row->recipe_hash == row->cached_effective_recipe_hash)
                    effective_recipe = row->cached_normalized_recipe;
                if (complement_dither)
                    ApplyComplementDitherRecipe(effective_recipe);
            }

            ::hgl::render::vulkan::ShaderProgram *program = EnsureTemplateGroupProgram(
                world, variant_table, runtime_table, row_id, shadow_pass,
                grp_desc.primitive_type, vertex_format,
                use_meshlet_task_pipeline,
                complement_dither ? &effective_recipe : nullptr,
                entity_id, carrier_template_id, g);
            if (!program || !render_pass || !pass_manager)
            {
                drop_group(g, "TemplateProgramUnavailable", "Template group program or render pass is unavailable");
                continue;
            }

            if (shadow_pass)
            {
                const MaterialRuntimeRow *resolved_row = runtime_table ? runtime_table->Get(row_id) : nullptr;
                if (!resolved_row)
                {
                    drop_group(g, "MissingMaterialRuntimeRow", "Template group material runtime row is unavailable");
                    continue;
                }
                effective_recipe = resolved_row->shadow_cached_normalized_recipe;
            }

            ::hgl::mtl::ResolvedMaterialRenderState render_state{};
            if (!::hgl::mtl::TryGetNormalizedRecipeRenderState(effective_recipe, render_state))
            {
                MLogErrorF(Vulkan,"[RenderPass::CreatePipeline] recipe not normalized (call NormalizeRecipe at the authoring/acquire boundary): '{}' domain={}",
                          effective_recipe.recipe_name.c_str(), ::hgl::mtl::GetMaterialDomainName(effective_recipe.domain));
                drop_group(g, "TemplatePipelineUnavailable", "Template group pipeline could not be resolved");
                continue;
            }

            ::hgl::mtl::MaterialPipelineConfig pipeline_config{};
            ::hgl::render::vulkan::Pipeline *pipeline = render_pass->CreatePipeline(program, render_state, &pipeline_config);
            if (!pipeline)
            {
                drop_group(g, "TemplatePipelineUnavailable", "Template group pipeline could not be resolved");
                continue;
            }

            DepthPrepassPipeline depth_prepass;
            MaterialDepthPrepassRole depth_role = MaterialDepthPrepassRole::None;
            ::hgl::mtl::MaterialPipelineConfig depth_source_config{};
            ::hgl::render::vulkan::ShaderProgram *depth_shadow_program = nullptr;
            auto *graphics_context = world->Environment().GetGraphicsContext();
            auto *material_manager =
                graphics_context ? graphics_context->GetMaterialManager() : nullptr;
            if(!shadow_pass
                && ClassifyDepthPrepassRole(
                    effective_recipe,grp_desc.primitive_type,
                    depth_role,depth_source_config)
                && depth_role==MaterialDepthPrepassRole::AlphaTestDepth)
            {
                depth_shadow_program = AcquireDepthPrepassProgram(
                    world,effective_recipe,grp_desc.primitive_type,
                    vertex_format,ProgramUsesMeshletTask(program));
                if(!depth_shadow_program)
                    depth_role = MaterialDepthPrepassRole::None;
            }

            if(!shadow_pass && depth_role!=MaterialDepthPrepassRole::None)
            {
                if(!ResolveDepthPrepassPipeline(
                        world,effective_recipe,depth_source_config,
                        program,depth_shadow_program,depth_role,depth_prepass))
                {
                    MLogWarningF(ECSRenderSystems,"[RenderCollect] Template depth-prepass pipeline unavailable (entity={} group={}); keeping group out of prepass",
                                entity_id.index,g);
                    depth_prepass = {};
                    depth_role = MaterialDepthPrepassRole::None;
                }
                else
                    depth_role = depth_prepass.role;
            }

            const bool depth_program_transferred =
                depth_shadow_program
                && depth_prepass.program == depth_shadow_program;
            auto &pipeline_table =
                world->RenderData().GetMaterialRuntimePipelineTable();
            pipeline_table.Set(entity_id,render_pass,pass_manager,
                               pipeline,pipeline_config,g,program);
            pipeline_table.SetDepthPrepass(
                entity_id,render_pass,pass_manager,depth_role,depth_prepass.pass,depth_prepass.pass_handle,
                depth_prepass.pipeline,depth_prepass.program,
                depth_prepass.config,g,
                depth_program_transferred ? material_manager : nullptr);
            if (depth_shadow_program && !depth_program_transferred && material_manager)
                material_manager->Release(depth_shadow_program);
            auto item = std::make_unique<ModelTemplateRenderItem>(
                entity_id, transform, row_id, g, carrier_template_id,
                render_pass, world);
            item->UpdateWorldMatrix();
            cache.renderItems.push_back(std::move(item));
            cache.renderableCount++;
            ++added;
            ++cache.collected_items;
            ++collected_groups;
        }

        if (trace)
            ::strncpy(trace->collect_status,
                      group_failed ? (collected_groups ? "partial" : "dropped")
                                   : (collected_groups ? "collected" : "filtered"),
                      sizeof(trace->collect_status) - 1);
        shadow_pass_idsum += (static_cast<uint64_t>(entity_id.index) << 16) | entity_id.generation;
        return true;
    }

}

