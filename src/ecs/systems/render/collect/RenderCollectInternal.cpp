#include<hgl/log/LogModules.h>
#include "RenderCollectInternal.h"

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include <hgl/scene/vulkan/assets/MaterialRecipeRegistry.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include <hgl/ecs/support/pipeline/PassCandidateExtractor.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/module/RenderPassManager.h>
#include <hgl/scene/module/ShaderProgramManager.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/render/vulkan/VKRenderPass.h>
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKShaderProgram.h>
#include <hgl/render/vulkan/VKTexture.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::ecs
{
    namespace detail
    {
        namespace render_collect
        {
            const char *GetOwnerName(const Entity *entity)
            {
                if (!entity)
                    return "<null-entity>";

                return entity->GetName().c_str();
            }

            GeometryData *FindGeometryOf(Entity *entity)
            {
                ECSContext *context = entity ? entity->GetContextAs<hgl::ecs::ECSContext>() : nullptr;

                return context ? context->GetGeometryData(entity) : nullptr;
            }

            MaterialData *FindMaterialDataOf(Entity *entity)
            {
                ECSContext *context = entity ? entity->GetContextAs<ECSContext>() : nullptr;
                return context ? context->RenderData().GetMaterialData(entity) : nullptr;
            }

            hgl::PrimitiveHandle GetSplinePrimitiveHandleForResolution(Entity *entity)
            {
                if (!entity)
                    return hgl::PrimitiveHandle();
                if (const auto *single = entity->GetComponent<SplineMeshComponent>())
                    return single->primitive_handle;
                if (const auto *instanced = entity->GetComponent<InstancedSplineMeshComponent>())
                    return instanced->primitive_handle;
                return hgl::PrimitiveHandle();
            }

            GeometryData::PrimitiveAssetView BorrowPrimitiveAssetForResolution(Entity *entity)
            {
                ECSContext *context = entity ? entity->GetContextAs<ECSContext>() : nullptr;
                if (!context)
                    return GeometryData::PrimitiveAssetView();
                if (GeometryData *geometry = FindGeometryOf(entity))
                    return geometry->BorrowPrimitiveAsset();

                const hgl::PrimitiveHandle handle = GetSplinePrimitiveHandleForResolution(entity);
                if (!handle.IsValid())
                    return GeometryData::PrimitiveAssetView();

                scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
                scene::PrimitiveAssetRegistry *registry =
                    graphics ? graphics->GetPrimitiveAssetRegistry() : nullptr;
                if (!registry)
                    return GeometryData::PrimitiveAssetView();
                return GeometryData::PrimitiveAssetView(registry->BorrowPrimitive(handle));
            }

            bool EnsureBorrowedGeometryRowReady(ECSContext *world,
                                                const scene::PrimitiveAsset *asset,
                                                uint32_t &out_geometry_id)
            {
                out_geometry_id = 0u;
                if (!world || !asset)
                    return false;

                const scene::Geometry *geometry = asset->GetGeometry();
                if (!geometry)
                    return false;

                uint32_t geometry_id = geometry->GetPublishedGeometryID();
                if (geometry_id == 0u)
                {
                    scene::GraphicsContext *graphics =
                        world->Environment().GetGraphicsContext();
                    scene::GlobalSSBOBufferRegistry *pool =
                        graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
                    ::hgl::render::vulkan::Device *device =
                        world->Environment().GetGPUDevice();
                    if (!pool || !device)
                        return false;

                    const_cast<scene::Geometry *>(geometry)
                        ->EnsureMeshDrawParams(pool, device);
                    geometry_id = geometry->GetPublishedGeometryID();
                }
                if (geometry_id == 0u)
                    return false;

                out_geometry_id = geometry_id;
                return true;
            }

            const ::hgl::mtl::MaterialRecipe *ResolvePrimitiveAssetMaterialRecipe(
                ECSContext *context,
                const ::hgl::scene::PrimitiveAsset *asset,
                const scene::PrimitiveVariantPurpose purpose)
            {
                if (!asset)
                    return nullptr;
                const scene::PrimitiveVariant *variant = asset->FindVariantByPurpose(purpose, 0u);
                if (!variant)
                    return asset->GetMaterialRecipe();
                if (variant->recipe_handle.IsValid())
                {
                    scene::GraphicsContext *graphics =
                        context ? context->Environment().GetGraphicsContext() : nullptr;
                    auto *registry =
                        graphics ? graphics->GetMaterialRecipeRegistry() : nullptr;
                    const auto *recipe_asset =
                        registry ? registry->Resolve(variant->recipe_handle) : nullptr;
                    return recipe_asset ? &recipe_asset->GetRecipe() : nullptr;
                }
                return variant->material_recipe;
            }

            MaterialRuntimeTable *GetRuntimeTable(ECSContext *world)
            {
                return world ? world->RenderData().RuntimeMaterials() : nullptr;
            }

            void CollectPrimitiveCandidates(ECSContext *world,
                                            ValueArray<pass_prepare::PassCandidateIdentity> &candidates)
            {
                candidates.Clear();
                if (!world)
                    return;

                pass_prepare::PassCandidateExtractionInputs inputs{};

                ValueArray<GeometryData *> geometry_rows;
                world->GetComponents<GeometryData>(geometry_rows);
                const int geometry_count = geometry_rows.GetCount();
                inputs.geometry_rows.Reserve(geometry_count);
                for (int i = 0; i < geometry_count; ++i)
                {
                    const GeometryData *geometry = geometry_rows[i];
                    const Entity *owner = geometry ? geometry->GetOwner() : nullptr;

                    pass_prepare::PassCandidateGeometryRow row{};
                    row.owner_present = owner != nullptr;
                    if (owner)
                    {
                        row.owner = owner->GetEntityID();
                        const Entity *resolved = world->GetEntity(row.owner);
                        row.resolved_generation = resolved
                            ? resolved->GetEntityID().generation : 0u;
                    }
                    inputs.geometry_rows.Add(row);
                }

                world->ForEachAliveEntity([&inputs](const Entity *alive)
                {
                    if (!alive)
                        return;

                    pass_prepare::PassCandidateAliveEntity row{};
                    row.id = alive->GetEntityID();
                    row.resolved_generation = row.id.generation;
                    row.has_geometry_component =
                        alive->GetComponent<GeometryData>() != nullptr;
                    row.has_gpu_model_ref =
                        alive->GetComponent<GPUModelRefComponent>() != nullptr;
                    row.has_gpu_instanced_batch =
                        alive->GetComponent<GPUInstancedModelBatchComponent>() != nullptr;
                    inputs.alive_entities.Add(row);
                });

                pass_prepare::PassCandidateExtractionResult result{};
                pass_prepare::ExtractPassCandidates(inputs, result);

                const int candidate_count = result.candidates.GetCount();
                candidates.Reserve(candidate_count);
                for (int i = 0; i < candidate_count; ++i)
                    candidates.Add(result.candidates[i]);
            }

            void ResolveMaterialFacts(ECSContext *world, EntityID entity_id,
                                      const MaterialRuntimeRow *row,
                                      uint32_t &material_id, uint32_t &texture_id)
            {
                material_id = row && row->data_index_row != uint32_t(-1) ? row->data_index_row : 0u;
                texture_id = row && row->material_texture_configuration.IsValid()
                    ? row->material_texture_configuration.row_index : 0u;
                const MaterialData *data = world ? world->RenderData().GetMaterialData(entity_id) : nullptr;
                if (const hgl::scene::GlobalSSBOBinding *binding =
                        data ? data->GetDataResourceBinding() : nullptr)
                {
                    if (binding->data_index != uint32_t(-1))
                        material_id = binding->data_index;
                }
            }

            // program 解析（forward 与 ShadowCaster 双槽）共用的构建上下文输入：
            // primitive 类型与顶点格式来自 asset（无 asset 时 Triangles + 空格式）。
            void GetPrimitiveProgramBuildInputs(
                Entity *primitive_comp,
                ::hgl::render::PrimitiveType &out_primitive_type,
                const scene::GeometryVertexFormat *&out_geometry_vertex_format)
            {
                out_primitive_type = ::hgl::render::PrimitiveType::Triangles;
                out_geometry_vertex_format = nullptr;

                const auto prim_view = BorrowPrimitiveAssetForResolution(primitive_comp);
                if (const auto *asset = prim_view.Get())
                {
                    if (auto *asset_geometry = asset->GetGeometry())
                        out_geometry_vertex_format =
                            &asset_geometry->GetGeometryVertexFormat();
                    out_primitive_type = asset->GetPrimitiveType();
                }
            }

            bool ResolveTemplateGroupBuildInputs(
                ECSContext *world,
                const ValueArray<uint32_t> &slot_geometry,
                const scene::GeometryVertexFormat *&out_geometry_vertex_format)
            {
                if (out_geometry_vertex_format)
                    return true;

                if (!world)
                    return false;

                auto *graphics = world->Environment().GetGraphicsContext();
                if (!graphics)
                    return false;

                auto *geometry_registry = graphics->GetGeometryAssetRegistry();
                if (!geometry_registry)
                    return false;

                for (int slot = 0; slot < slot_geometry.GetCount(); ++slot)
                {
                    const uint32_t geometry_id = slot_geometry[slot];
                    if (geometry_id == 0u)
                        continue;

                    const auto &assets = geometry_registry->GetAssets();
                    for (int asset_index = 0; asset_index < assets.GetCount(); ++asset_index)
                    {
                        auto *asset = assets[asset_index];
                        auto *geometry = asset ? asset->GetGeometry() : nullptr;
                        // S2：这里拿行号做反向匹配，用「已发布」口径与所有缓存侧一致（I1）；
                        // 未发布的瞬时行号不该被判成「缓存里那个几何体」。
                        if (geometry && geometry->GetPublishedGeometryID() == geometry_id)
                        {
                            out_geometry_vertex_format =
                                &geometry->GetGeometryVertexFormat();
                            return true;
                        }
                    }
                }

                return false;
            }

            bool ClassifyDepthPrepassRole(
                const ::hgl::mtl::MaterialRecipe &recipe,
                const ::hgl::render::PrimitiveType primitive_type,
                MaterialDepthPrepassRole &role,
                ::hgl::mtl::MaterialPipelineConfig &source_config)
            {
                ::hgl::mtl::ResolvedMaterialRenderState state{};
                if(!::hgl::mtl::TryGetNormalizedRecipeRenderState(recipe,state))
                {
                    MLogErrorF(ECSRenderSystems,"[RenderCollect] Depth-role classification requires a normalized material recipe");
                    return false;
                }

                source_config = state.pipeline_config;
                role = ClassifyMaterialDepthPrepassRole(
                    state,primitive_type==::hgl::render::PrimitiveType::Triangles);
                return true;
            }

            bool ApplyComplementDitherRecipe(::hgl::mtl::MaterialRecipe &recipe)
            {
                if (!recipe.has_compile_defines)
                {
                    recipe.compile_defines.clear();
                    int define_count = 0;
                    const char *const *defines = ::hgl::mtl::GetMaterialDomainCompileDefines(
                        recipe.domain, define_count);
                    for (int di = 0; di < define_count; ++di)
                        if (defines && defines[di])
                            recipe.compile_defines.emplace_back(defines[di]);
                    recipe.has_compile_defines = true;
                }
                bool has_complement = false;
                for (const std::string &define : recipe.compile_defines)
                    if (define == "HGL_ALPHA_DITHER_COMPLEMENT_V1")
                    {
                        has_complement = true;
                        break;
                    }
                if (!has_complement)
                    recipe.compile_defines.emplace_back("HGL_ALPHA_DITHER_COMPLEMENT_V1");
                ::hgl::mtl::NormalizeRecipe(recipe);
                return true;
            }

            bool ResolveDepthPrepassPipeline(
                ECSContext *world,
                const ::hgl::mtl::MaterialRecipe &recipe,
                const ::hgl::mtl::MaterialPipelineConfig &source_config,
                ::hgl::render::vulkan::ShaderProgram *forward_program,
                ::hgl::render::vulkan::ShaderProgram *shadow_program,
                const MaterialDepthPrepassRole role,
                DepthPrepassPipeline &result)
            {
                result = {};
                result.role = role;
                if(role==MaterialDepthPrepassRole::None)
                    return true;

                ::hgl::mtl::ResolvedMaterialRenderState render_state{};
                if (!::hgl::mtl::TryGetNormalizedRecipeRenderState(recipe, render_state))
                {
                    MLogErrorF(Vulkan,"[RenderPass::CreatePipeline] recipe not normalized (call NormalizeRecipe at the authoring/acquire boundary): '{}' domain={}",
                              recipe.recipe_name.c_str(), ::hgl::mtl::GetMaterialDomainName(recipe.domain));
                    return false;
                }

                if(!world)
                    return false;

                auto *target = world->Environment().GetRenderTarget();
                auto *depth = target && target->hasDepth()
                    ? target->GetDepthTexture() : nullptr;
                if(!depth)
                {
                    result.role = MaterialDepthPrepassRole::None;
                    return true;
                }

                auto *graphics = world->Environment().GetGraphicsContext();
                auto *render_pass_manager =
                    graphics ? graphics->GetRenderPassManager() : nullptr;
                if(!render_pass_manager)
                    return false;

                ::hgl::render::vulkan::RenderPass *depth_pass =
                    render_pass_manager->AcquireDepthOnlyRenderPass(depth->GetFormat());
                if(!depth_pass)
                {
                    MLogWarningF(ECSRenderSystems,"[RenderCollect] Could not acquire depth-only RenderPass (format={})",
                                static_cast<uint32_t>(depth->GetFormat()));
                    return false;
                }
                result.pass = depth_pass;
                result.pass_handle = render_pass_manager->HandleOf(depth_pass);
                if(!result.pass_handle.IsValid())
                {
                    MLogWarningF(ECSRenderSystems,"[RenderCollect] Depth-only RenderPass has no registered identity");
                    return false;
                }

                result.config = MakeDepthPrepassPipelineConfig(source_config);
                if(role==MaterialDepthPrepassRole::OpaqueDepthOnly)
                {
                    if(!forward_program)
                        return false;
                    result.program = forward_program;
                    result.pipeline = depth_pass->CreatePipeline(
                        forward_program,render_state,&result.config);
                    if(result.pipeline)
                        result.config = MakeDepthPrepassPipelineConfig(source_config);
                }
                else
                {
                    if(!shadow_program)
                    {
                        MLogWarningF(ECSRenderSystems,"[RenderCollect] Alpha-test depth role has no ShadowDepth program");
                        return false;
                    }
                    result.program = shadow_program;
                    result.pipeline = depth_pass->CreatePipeline(
                        shadow_program,render_state,&result.config);
                    if(result.pipeline)
                        result.config = MakeDepthPrepassPipelineConfig(source_config);
                }

                if(!result.pipeline)
                {
                    MLogWarningF(ECSRenderSystems,"[RenderCollect] Could not resolve depth-prepass pipeline for role={}",
                                static_cast<uint32_t>(role));
                    return false;
                }

                return true;
            }

            ::hgl::render::vulkan::ShaderProgram *AcquireDepthPrepassProgram(
                ECSContext *world,
                const ::hgl::mtl::MaterialRecipe &recipe,
                const ::hgl::render::PrimitiveType primitive_type,
                const scene::GeometryVertexFormat *vertex_format,
                const bool use_meshlet_task_pipeline)
            {
                auto *graphics = world
                    ? world->Environment().GetGraphicsContext() : nullptr;
                auto *material_manager =
                    graphics ? graphics->GetMaterialManager() : nullptr;
                if(!material_manager)
                {
                    MLogWarningF(ECSRenderSystems,"[RenderCollect] Depth-prepass program has no material manager");
                    return nullptr;
                }

                ::hgl::mtl::ResolvedMaterial definition{};
                if(!ResolveResolvedMaterial(recipe,definition))
                    return nullptr;

                ::hgl::mtl::MaterialBuildRequest request{};
                request.recipe = recipe;
                request.primitive_type = primitive_type;
                request.vertex_input = ::hgl::scene::ProjectMaterialVertexInputFacts(vertex_format);
                request.shader_program_purpose =
                    ::hgl::mtl::ShaderProgramPurpose::ShadowDepth;
                request.use_meshlet_task_pipeline = use_meshlet_task_pipeline;
                if(!scene::SelectCurrentScenePassProfileRequest(
                        definition,request,request.render_template_request))
                {
                    MLogWarningF(ECSRenderSystems,"[RenderCollect] Could not select ShadowDepth depth-prepass program");
                    return nullptr;
                }

                return material_manager->AcquireShaderProgram(request);
            }

            bool ProgramUsesMeshletTask(const ::hgl::render::vulkan::ShaderProgram *program)
            {
                if(!program)
                    return false;

                const auto &stages = program->GetStageList();
                for(int i=0;i<stages.GetCount();++i)
                    if(stages[i].stage==VK_SHADER_STAGE_TASK_BIT_EXT)
                        return true;

                return false;
            }
        }//namespace render_collect
    }//namespace detail
}//namespace hgl::ecs
