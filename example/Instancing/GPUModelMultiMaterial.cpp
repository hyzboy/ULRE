#include<hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/app/WorkManager.h>
#include <hgl/app/AppExit.h>
#include <hgl/ecs/components/GPUModelRefComponent.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/support/material/MaterialAuthoringSideTable.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/components/ShadowProxy.h>
#include <hgl/ecs/core/render/ModelTemplateRenderItem.h>
#include <hgl/ecs/systems/render/collect/RenderCollectSystem.h>
#include <hgl/ecs/systems/render/light_shadow/EnvironmentSystem.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>
#include <hgl/ecs/systems/render/streaming/TextureStreamingSystem.h>
#include <hgl/ecs/support/cull/GPUCullSystem.h>
#if ULRE_ENABLE_PROFILING
#include <hgl/ecs/support/debug/ProfOverlaySystem.h>
#endif
#include <hgl/ecs/support/material/ModelTemplateBuilder.h>
#include <hgl/ecs/support/material/ManagedModelTemplate.h>
#include <hgl/ecs/support/material/ManagedMaterialRuntime.h>
#include <hgl/ecs/support/material/MaterialRuntimePipelineTable.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/ecs/support/storage/MainFrameTopologySnapshot.h>
#include <hgl/ecs/support/storage/EntityRenderIDTable.h>
#include <hgl/ecs/support/storage/EntityGPUTable.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/GPUBuffer.h>
#include <hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include <hgl/render/vulkan/VKBufferReadback.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/util/hash/FNV1a.h>
#include "../Shared/ExampleAppBase.h"
#include <cstdlib>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;




using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    constexpr float PartX(uint32_t part) { return (float(part) - 1.0f) * 0.85f; }
    constexpr float ModelX(uint32_t model) { return (float(model) - 1.0f) * 3.2f; }

    struct GMMResult
    {
        bool selfcheck = false;
        bool failed = false;
        bool render_complete = false;
        bool retirement_verified = false;
        uint32_t fail_phase = 0;
        uint32_t fail_frame = 0;
    };

    GMMResult gmm_result;
}

class GPUModelMultiMaterialApp final : public ulre_example::ExampleAppBase
{
    ECSContext *world = nullptr;
    GlobalSSBOBufferRegistry *registry = nullptr;
    Entity *camera_entity = nullptr;
    Entity *models[3]{};
    Entity *probe = nullptr;
    Entity *line_probe = nullptr;
    Entity *ground = nullptr;
    Geometry *cube = nullptr;
    Geometry *sphere = nullptr;
    GeometryHandle cube_handle{};
    GeometryVertexFormat vertex_format;
    ::hgl::mtl::MaterialRecipe recipes[3];
    PrimitiveAsset assets[3];
    PrimitiveAsset sphere_asset;
    PrimitiveAsset line_asset;
    PrimitiveAsset ground_asset;
    ::hgl::mtl::MaterialRecipe lit_recipes[2];
    ::hgl::mtl::MaterialRecipe ground_recipe;

    /// 配方只存资源身份，句柄由 TextureManager 持有。自查需要读就绪/改状态时必须按 ID 借用；
    /// 解析失败返回 nullptr（表已换代 / 未就绪），调用点一律按「不可用」处理。
    TextureAsset *BorrowRecipeTexture(::hgl::mtl::MaterialRecipe &recipe, size_t index)
    {
        auto *textures = GetManager<TextureManager>();
        return (textures && index < recipe.textures.size())
            ? textures->ResolveTextureAssetByResourceId(recipe.textures[index].resource_id.c_str())
            : nullptr;
    }

    GlobalSSBOBinding data[3]{};
    GlobalSSBOBinding lit_data{};
    ModelTemplatePartInput parts[3];
    ManagedModelPartInput managed_parts[3];
    ManagedMaterialRuntime base_materials[3];
    ManagedMaterialRuntime lit_materials[2];
    ManagedModelTemplate template_model;
    ManagedModelTemplate lit_models[2];
    uint32_t template_id = 0;
    uint32_t legacy_template_id = 0, legacy_part_id = 0, legacy_texture_id = 0;
    uint32_t frame = 0;
    uint32_t phase = 0;
    uint32_t phase_samples = 0;
    uint32_t frame_limit = 240;
    uint64_t baseline_hash = 0;
    uint64_t previous_hash = 0;
    bool selfcheck = false;
    bool sample_done = false;
    bool sample_ok = false;
    bool core_only = false;
    bool reverse_creation = false;
    uint64_t placeholder_hash = 0;
    uint32_t warmup = 0;
    uint32_t lit_templates[2]{};
    uint64_t lit_hash = 0, shadow_hash = 0;
    ShaderProgram *lit_program = nullptr;
    uint32_t retired_id = 0, retired_first = 0;
    uint32_t baseline_templates = 0, baseline_parts = 0, baseline_refs[3]{};
    uint32_t lifecycle_cycles = 0, lifecycle_frames = 0;
    ssbo::EmissiveSurfaceRow original_row2{};
    uint64_t row_update_revision = 0, row_update_cache_hits = 0;
    uint64_t fallback_count_before = 0;
    uint64_t invalidated_snapshot_commits = 0;
    bool fallback_fixture = false;
    TextureAsset *mipmap_variants[2]{};
    Texture2D *mipmap_raced_sync = nullptr;
    bool mipmap_checked = false;
    uint64_t initial_registry_generation = 0;
    bool release_completed = false;
    bool release_cleanup_ok = false;

    MaterialRuntimeRowID EntityRow(const Entity *entity) const
    {
        const auto *slot = world->RenderData().RuntimeMaterials()->GetSlot(entity->GetEntityID());
        return slot && slot->valid ? slot->row : INVALID_MATERIAL_RUNTIME_ROW_ID;
    }

    void LatchFailure(const char *reason)
    {
        if (gmm_result.failed)
            return;
        gmm_result.failed = true;
        gmm_result.fail_phase = phase;
        gmm_result.fail_frame = frame;
        GLogError(u8"[GMM] FAIL phase=%u frame=%u: %s", phase, frame, reason);
    }

    void Fail(const char *reason)
    {
        LatchFailure(reason);
        hgl::app::RequestAppExit(1);
    }

    MaterialRuntimeRowID BaseRow(uint32_t index) const
    {
        return base_materials[index].IsReady()
            ? base_materials[index].row : INVALID_MATERIAL_RUNTIME_ROW_ID;
    }

    MaterialRuntimeRowID LitRow(uint32_t index) const
    {
        return lit_materials[index].IsReady()
            ? lit_materials[index].row : INVALID_MATERIAL_RUNTIME_ROW_ID;
    }

    bool PrepareManagedMaterialRow(ManagedMaterialRuntime &slot,
                                   const ::hgl::mtl::MaterialRecipe &recipe,
                                   const GlobalSSBOBinding &binding)
    {
        if (slot.IsReady())
            return true;
        ManagedMaterialInput input{};
        input.recipe = &recipe;
        input.material_binding = binding;
        input.vertex_format = &vertex_format;
        input.primitive_type = PrimitiveType::Triangles;
        const ManagedMaterialStatus status =
            PrepareManagedMaterial(world, input, slot);
        if (status == ManagedMaterialStatus::Failed)
        {
            Fail("managed material preparation failed");
            return false;
        }
        return status == ManagedMaterialStatus::Ready;
    }

    bool EnsureManagedMaterials()
    {
        bool all_ready = true;
        for (uint32_t i = 0; i < 3; ++i)
        {
            if (!PrepareManagedMaterialRow(base_materials[i], recipes[i], data[i]))
            {
                if (gmm_result.failed)
                    return false;
                all_ready = false;
            }
        }
        for (uint32_t i = 0; i < 2; ++i)
        {
            if (!PrepareManagedMaterialRow(lit_materials[i], lit_recipes[i], lit_data))
            {
                if (gmm_result.failed)
                    return false;
                all_ready = false;
            }
        }
        return all_ready;
    }

    bool ReleaseManagedMaterials()
    {
        bool released = true;
        for (auto &material : base_materials)
            if (material.IsReady() && !ReleaseManagedMaterial(world, material))
            {
                LatchFailure("managed base material release rejected");
                released = false;
            }
        for (auto &material : lit_materials)
            if (material.IsReady() && !ReleaseManagedMaterial(world, material))
            {
                LatchFailure("managed lit material release rejected");
                released = false;
            }
        return released;
    }

    Entity *CreatePrimitive(const char *name, const math::Vector3f &position, PrimitiveAsset *asset)
    {
        auto *entity = world->CreateEntity<Entity>(name);
        auto transform = world->Spatial().GetTransform(world->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
        transform.SetLocalPosition(position);
        world->GetOrCreateGeometryData(entity)->SetPrimitiveAsset(asset);
        entity->AddComponent<ShadowProxy>()->SetCastShadow(false);
        return entity;
    }

    bool Publish()
    {
        for (uint32_t p = 0; p < 3; ++p)
        {
            const uint32_t material = p == 1 ? 1u : 0u;
            const MaterialRuntimeRowID row = BaseRow(material);
            if (row == INVALID_MATERIAL_RUNTIME_ROW_ID)
            {
                Fail("base material row unavailable");
                return false;
            }
            parts[p].material.runtime_row = row;
            managed_parts[p].material.runtime_row = row;
        }
        const ModelTemplateBuildStatus status = PrepareManagedModelTemplate(
            world, managed_parts, 3u, template_model);
        if (status == ModelTemplateBuildStatus::Failed)
        {
            Fail("template build failed");
            return false;
        }
        if (status != ModelTemplateBuildStatus::Ready || !template_model.IsReady())
            return false;
        template_id = template_model.template_id;
        const auto *binding = world->RenderData().TemplateMaterials()->FindBinding(template_id);
        if (!binding || binding->groups.GetCount() != 2)
        {
            Fail("expected two real shading groups");
            return false;
        }
        for (uint32_t n = 0; n < 3; ++n)
        {
            const uint32_t i = reverse_creation ? 2u - n : n;
            models[i] = world->CreateEntity<Entity>("MultiMaterialModel");
            auto transform = world->Spatial().GetTransform(world->Spatial().CreateTransform(models[i]->GetEntityID(), Mobility::Static));
            transform.SetLocalPosition({ModelX(i), 0.0f, 0.5f});
            models[i]->AddComponent<GPUModelRefComponent>()->SetTemplateBinding(template_id);
            models[i]->AddComponent<ShadowProxy>();
            if (models[i]->GetComponent<hgl::ecs::GeometryData>())
            {
                Fail("model must not have representative GeometryData");
                return false;
            }
        }
        if (phase == 0u && selfcheck && !core_only)
        {
            ReplaceWithLit(0u);
            if (gmm_result.failed)
                return false;
            models[2]->GetComponent<GPUModelRefComponent>()->SetTemplateBinding(template_id);
            const auto *row = world->RenderData().RuntimeMaterials()->Get(LitRow(0));
            placeholder_hash = row ? row->material_texture_configuration_hash : 0u;
            if (const TextureAsset *rec0 = BorrowRecipeTexture(lit_recipes[0], 0))
            {
                if (rec0->IsReady())
                {
                    Fail("streaming fixture must start with an unresolved texture");
                    return false;
                }
            }
            else
            {
                Fail("streaming fixture recipe texture handle is invalid");
                return false;
            }
            GLogInfo(u8"[GMM] TEXTURE placeholder template=%u row=%u", lit_templates[0], LitRow(0));
        }
        if (selfcheck)
            warmup = 2u;
        return true;
    }

    void ReplaceWithLit(uint32_t index)
    {
        if (gmm_result.failed)
            return;
        if (lit_templates[index])
        {
            models[2]->GetComponent<GPUModelRefComponent>()->SetTemplateBinding(lit_templates[index]);
            world->MarkTopologyChanged(TopologyChange::ModelTemplate);
            return;
        }
        ManagedModelPartInput replacement[3];
        for (uint32_t p = 0; p < 3; ++p)
        {
            replacement[p] = managed_parts[p];
            replacement[p].material.runtime_row = LitRow(index);
            replacement[p].material.can_cast_shadow = true;
        }
        const ModelTemplateBuildStatus status = PrepareManagedModelTemplate(
            world, replacement, 3u, lit_models[index]);
        if (status != ModelTemplateBuildStatus::Ready || !lit_models[index].IsReady())
        {
            Fail("ready replacement did not publish");
            return;
        }
        const uint32_t built = lit_models[index].template_id;
        lit_templates[index] = built;
        models[2]->GetComponent<GPUModelRefComponent>()->SetTemplateBinding(built);
        world->MarkTopologyChanged(TopologyChange::ModelTemplate);
    }

    void CheckPendingReplacement()
    {
        if (gmm_result.failed)
            return;
        auto *templates = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        auto *part_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelPartPool);
        const auto template_count = templates->GetActiveCount();
        const auto part_count = part_pool->GetActiveCount();
        const auto old_id = models[2]->GetComponent<GPUModelRefComponent>()->GetTemplateID();
        ModelTemplatePartInput replacement[3];
        for (uint32_t p = 0; p < 3; ++p) replacement[p] = parts[p];
        replacement[1].geometry = nullptr;
        ModelTemplateBuildStatus status;
        if (BuildMultiMaterialModelTemplate(registry, world, replacement, 3u, &status)
         || status != ModelTemplateBuildStatus::Pending)
        {
            Fail("missing geometry must wait without publishing");
            return;
        }
        replacement[1] = parts[1];
        replacement[1].material.runtime_row = INVALID_MATERIAL_RUNTIME_ROW_ID;
        if (BuildMultiMaterialModelTemplate(registry, world, replacement, 3u, &status)
         || status != ModelTemplateBuildStatus::Pending
         || templates->GetActiveCount() != template_count || part_pool->GetActiveCount() != part_count
         || models[2]->GetComponent<GPUModelRefComponent>()->GetTemplateID() != old_id)
        {
            Fail("pending replacement allocated rows or changed the visible template");
            return;
        }
        GLogInfo(u8"[GMM] Pending replacements preserved template=%u and pool counts", old_id);
    }

    void CheckFailedPublication()
    {
        if (gmm_result.failed)
            return;
        auto *templates = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        auto *part_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelPartPool);
        const auto template_count = templates->GetActiveCount();
        const auto part_count = part_pool->GetActiveCount();
        const auto *binding = world->RenderData().TemplateMaterials()->FindBinding(template_id);
        const auto refs = world->RenderData().RuntimeMaterials()->GetRefCount(BaseRow(0));
        if (ReleaseManagedModelTemplate(world, template_model)
         || !template_model.IsReady() || template_id == 0u
         || templates->IsPendingRelease(template_id)
         || world->RenderData().TemplateMaterials()->FindBinding(template_id) != binding)
        {
            Fail("destroying a live shared template must be rejected");
            return;
        }

        ValueArray<uint32_t> held;
        const auto available = part_pool->GetRowCapacity() - part_count;
        bool fixture_ready = true;
        for (uint32_t i = 0; i < available; ++i)
        {
            const auto row = part_pool->Acquire();
            if (row == ActiveRowPool::InvalidRowID)
            {
                Fail("could not prepare allocation rollback fixture");
                fixture_ready = false;
                break;
            }
            held.Add(row);
        }
        uint32_t failed = 0u;
        ModelTemplateBuildStatus status = ModelTemplateBuildStatus::Pending;
        if (fixture_ready)
            failed = BuildMultiMaterialModelTemplate(registry, world, parts, 3u, &status);
        bool all_released = true;
        for (const auto row : held)
            if (!part_pool->Release(row))
                all_released = false;
        if (!all_released)
            Fail("could not release allocation rollback fixture");
        if (gmm_result.failed)
            return;
        if (failed || status != ModelTemplateBuildStatus::Failed
         || templates->GetActiveCount() != template_count || part_pool->GetActiveCount() != part_count
         || world->RenderData().RuntimeMaterials()->GetRefCount(BaseRow(0)) != refs
         || world->RenderData().TemplateMaterials()->FindBinding(template_id) != binding
         || models[2]->GetComponent<GPUModelRefComponent>()->GetTemplateID() != template_id)
        {
            Fail("allocation failure changed live template, references or pool counts");
            return;
        }
        GLogInfo(u8"[GMM] ROLLBACK live destroy rejected; exhausted part pool preserved published template");
    }

    void InstallLegacyPartMaterialFixture()
    {
        const auto *source = registry->GetTypedRow<ssbo::ModelTemplateRow>(
            ::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
        const auto *source_part = source ? registry->GetTypedRow<ssbo::ModelPartRow>(
            ::hgl::scene::GlobalSSBOType::ModelPartPool, source->part_offset) : nullptr;
        const auto *lit_row = world->RenderData().RuntimeMaterials()->Get(LitRow(0));
        if (!source || !source_part || !lit_row || !lit_row->material_texture_configuration.IsValid())
        {
            Fail("legacy material fixture source unavailable");
            return;
        }

        ssbo::ModelTemplateRow model = *source;
        ssbo::ModelPartRow part = *source_part;
        legacy_template_id = registry->Acquire(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        legacy_part_id = registry->Acquire(::hgl::scene::GlobalSSBOType::ModelPartPool);
        if (legacy_template_id == ActiveRowPool::InvalidRowID || legacy_part_id == ActiveRowPool::InvalidRowID)
        {
            if (legacy_template_id != ActiveRowPool::InvalidRowID)
                registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, legacy_template_id);
            if (legacy_part_id != ActiveRowPool::InvalidRowID)
                registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelPartPool, legacy_part_id);
            legacy_template_id = legacy_part_id = 0u;
            Fail("legacy material fixture allocation failed");
            return;
        }
        model.part_offset = legacy_part_id;
        model.part_count = 1u;
        model.part_bucket_count = 1u;
        model.shading_group_count = 1u;
        part.local_matrix = math::Matrix4f(1.0f);
        part.shading_group = 0u;
        part.bucket_slot = 0u;
        part.material_id = data[2].data_index;
        legacy_texture_id = lit_row->material_texture_configuration.row_index;
        part.texture_id = legacy_texture_id;
        part.part_flags |= ssbo::kModelPartFlagHasMaterial;
        if (!registry->Write(::hgl::scene::GlobalSSBOType::ModelPartPool, legacy_part_id, part)
         || !registry->Write(::hgl::scene::GlobalSSBOType::ModelTemplatePool, legacy_template_id, model))
        {
            Fail("legacy material fixture publication failed");
            return;
        }
        probe->GetComponent<GPUModelRefComponent>()->SetTemplateBinding(legacy_template_id);
    }

    void RemoveLegacyPartMaterialFixture()
    {
        if (gmm_result.failed)
            return;
        probe->GetComponent<GPUModelRefComponent>()->SetTemplateBinding(0u);
        if (!GetDevice()->WaitIdle()
         || !world->RenderData().TemplateMaterials()->UnregisterBinding(legacy_template_id)
         || !registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelTemplatePool, legacy_template_id)
         || !registry->ReleaseID(::hgl::scene::GlobalSSBOType::ModelPartPool, legacy_part_id))
        {
            Fail("legacy material fixture cleanup failed");
            return;
        }
        legacy_template_id = legacy_part_id = legacy_texture_id = 0u;
    }

    void RetireInstances()
    {
        if (gmm_result.failed)
            return;
        const auto *row = registry->GetTypedRow<ssbo::ModelTemplateRow>(
            ::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
        if (!row)
        {
            Fail("template retirement source row unavailable");
            return;
        }
        const uint32_t retiring_id = template_id;
        retired_id = retiring_id;
        retired_first = row->part_offset;
        for (auto *&model : models)
        {
            world->DestroyEntity(model->GetEntityID());
            model = nullptr;
        }
        if (!ReleaseManagedModelTemplate(world, template_model)
         || world->RenderData().TemplateMaterials()->FindBinding(retiring_id)
         || !registry->GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool)->IsPendingRelease(retiring_id))
        {
            Fail("template retirement did not detach and defer GPU rows");
            return;
        }
        template_id = 0u;
        lifecycle_frames = 0u;
    }

    void BeginLifecycle()
    {
        if (gmm_result.failed)
            return;
        world->RenderData().TemplateMaterials()->CollectRetiredTemplates();
        auto *pool = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        const auto a = pool->Acquire();
        const auto b = pool->Acquire();
        if (a == ActiveRowPool::InvalidRowID || b == ActiveRowPool::InvalidRowID
         || !pool->ReleaseDeferred(a, 1u, this)
         || !pool->ReleaseDeferred(b, 1u, &lifecycle_cycles)
         || pool->CollectRecyclable(0u, nullptr, this) != 0u
         || !pool->IsActive(a) || !pool->IsActive(b)
         || pool->CollectRecyclable(1u, nullptr, this) != 1u
         || pool->IsActive(a) || !pool->IsActive(b)
         || pool->CollectRecyclable(1u, nullptr, &lifecycle_cycles) != 1u
         || pool->IsActive(b))
        {
            Fail("retirement completion epochs or owner domains crossed");
            return;
        }
        baseline_templates = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool)->GetActiveCount() - 1u;
        baseline_parts = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelPartPool)->GetActiveCount() - 3u;
        for (uint32_t i = 0; i < 3; ++i)
            baseline_refs[i] = world->RenderData().RuntimeMaterials()->GetRefCount(BaseRow(i)) - (i < 2u ? 1u : 0u);
        phase = 17u;
        RetireInstances();
    }

    void RunLifecycle()
    {
        if (gmm_result.failed)
            return;
        auto *table = world->RenderData().TemplateMaterials();
        table->CollectRetiredTemplates();
        if (template_id)
        {
            if (++lifecycle_frames >= 4u)
                RetireInstances();
            return;
        }
        auto *templates = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        auto *part_pool = registry->GetPool(::hgl::scene::GlobalSSBOType::ModelPartPool);
        if (templates->IsActive(retired_id))
            return;
        if (templates->GetActiveCount() != baseline_templates || part_pool->GetActiveCount() != baseline_parts)
        {
            Fail("template/part active counts did not return to their baseline");
            return;
        }
        for (uint32_t i = 0; i < 3; ++i)
            if (world->RenderData().RuntimeMaterials()->GetRefCount(BaseRow(i)) != baseline_refs[i])
            {
                Fail("shared runtime material references leaked");
                return;
            }
        GLogInfo(u8"[GMM] LIFETIME cycle=%u templates=%u parts=%u refs=%u,%u,%u",
                 lifecycle_cycles, baseline_templates, baseline_parts,
                 baseline_refs[0], baseline_refs[1], baseline_refs[2]);
        if (++lifecycle_cycles < 4u)
        {
            if (!Publish())
            {
                if (!gmm_result.failed)
                    Fail("retired template could not be rebuilt");
                return;
            }
            if (gmm_result.failed)
                return;
            const auto *row = registry->GetTypedRow<ssbo::ModelTemplateRow>(
                ::hgl::scene::GlobalSSBOType::ModelTemplatePool, template_id);
            if (row->part_offset != retired_first)
            {
                Fail("contiguous part rows were not reused after retirement");
                return;
            }
            return;
        }
        auto collect = world->GetSystem<RenderCollectSystem>();
        const auto hits = collect ? collect->GetCollectCacheHits() : 0u;
        if (world->Runner().GetMainFrameTopology().IsCollectCacheEnabled() && !hits)
        {
            Fail("cache enabled but never replayed");
            return;
        }
        GLogInfo(u8"[GMM] CACHE hits=%llu", static_cast<unsigned long long>(hits));
        gmm_result.render_complete = true;
        hgl::app::RequestAppExit(0);
    }

    int ReadColor(const ValueArray<uint8_t> &pixels, const TextureReadbackInfo &info,
                  const math::Vector3f &position)
    {
        const auto *camera = world->GetCameraByEntity(camera_entity);
        const auto clip = camera->camera_info.Project(position);
        if (clip.w <= 0.0f)
            return -1;
        const int x = int((clip.x / clip.w * 0.5f + 0.5f) * float(info.width));
        const int y = int((clip.y / clip.w * 0.5f + 0.5f) * float(info.height));
        if (x < 2 || y < 2 || x + 2 >= int(info.width) || y + 2 >= int(info.height))
            return -1;
        uint32_t channels[3]{};
        for (int dy = -2; dy <= 2; ++dy)
        for (int dx = -2; dx <= 2; ++dx)
        {
            const uint32_t offset = (uint32_t(y + dy) * info.width + uint32_t(x + dx)) * 4u;
            if (info.format == PF_BGRA8UN || info.format == PF_RGBA8UN)
            {
                channels[0] += pixels[offset + (info.format == PF_BGRA8UN ? 2 : 0)];
                channels[1] += pixels[offset + 1];
                channels[2] += pixels[offset + (info.format == PF_BGRA8UN ? 0 : 2)];
            }
            else if (info.format == PF_A2BGR10UN || info.format == PF_A2RGB10UN)
            {
                const uint32_t value = *reinterpret_cast<const uint32_t *>(pixels.GetData() + offset);
                const uint32_t c0 = value & 1023u;
                const uint32_t c2 = (value >> 20) & 1023u;
                channels[0] += info.format == PF_A2BGR10UN ? c0 : c2;
                channels[1] += (value >> 10) & 1023u;
                channels[2] += info.format == PF_A2BGR10UN ? c2 : c0;
            }
            else
                return -1;
        }
        for (int c = 0; c < 3; ++c)
            if (channels[c] > 2u * channels[(c + 1) % 3]
             && channels[c] > 2u * channels[(c + 2) % 3])
                return c;
        return -1;
    }

    bool CheckGPU()
    {
        auto cull = world->GetSystem<GPUCullSystem>();
        if (!cull || !cull->SyncForParityReadback())
            return false;
        const auto *counts = cull->MapCurrentBatchCounters(0u);
        if (!counts)
            return false;
        const uint32_t batches = cull->GetBatchCount();
        bool ok = batches >= 2u && counts[batches] == 0u;
        uint32_t histogram[3]{};
        uint32_t total = 0;
        uint32_t lit_texture_count = 0;
        uint32_t legacy_pair_count = 0;
        uint32_t line_bucket_count = 0;
        uint32_t topology_bucket_counts[4]{};
        const auto lit_row_id = phase == 12u ? LitRow(1) : LitRow(0);
        const auto *lit_row = world->RenderData().RuntimeMaterials()->Get(lit_row_id);
        for (uint32_t b = 0; b < batches; ++b)
        {
            uint32_t base = 0, capacity = 0;
            if (!cull->GetBatchLayout(0u, b, base, capacity) || counts[b] > capacity)
            {
                ok = false;
                break;
            }
            const uint32_t count = counts[b];
            if (phase == 13u && b < 4u)
                topology_bucket_counts[b] = count;
            if (!count)
                continue;
            auto *buffer = cull->GetMtlOutBuffer();
            const auto *rows = static_cast<const ::hgl::mtl::MaterialInstanceAddresses *>(
                buffer->GetGPUBuffer()->Map(uint64_t(base) * sizeof(::hgl::mtl::MaterialInstanceAddresses),
                            uint64_t(count) * sizeof(::hgl::mtl::MaterialInstanceAddresses)));
            if (!rows)
            {
                ok = false;
                break;
            }
            uint32_t line_rows = 0;
            for (uint32_t r = 0; r < count; ++r)
            {
                bool found = false;
                for (uint32_t c = 0; c < 3; ++c)
                    if (rows[r].payload_index == data[c].data_index)
                    {
                        ++histogram[c];
                        found = true;
                        break;
                    }
                if (phase <= 8u || phase == 13u)
                    ok &= found;
                if (lit_row && rows[r].texture_reference_index == lit_row->material_texture_configuration.row_index)
                    ++lit_texture_count;
                if (rows[r].payload_index == data[2].data_index
                 && rows[r].texture_reference_index == legacy_texture_id)
                    ++legacy_pair_count;
                if (phase == 13u && rows[r].payload_index == data[2].data_index
                 && rows[r].texture_reference_index != legacy_texture_id)
                    ++line_rows;
            }
            if (line_rows)
            {
                ++line_bucket_count;
                ok &= line_rows == 1u && count == 1u;
            }
            buffer->GetGPUBuffer()->Unmap();
            total += count;
        }
        cull->UnmapCurrentBatchCounters();
        uint32_t expected[3]{7u, 3u, 0u};
        if (phase == 3) { expected[0] = 7; expected[1] = 2; expected[2] = 0; }
        if (phase == 2 || phase == 5 || phase == 6) { expected[0] = 6; expected[1] = 3; expected[2] = 1; }
        if (phase == 13) { expected[0] = 6; expected[1] = 3; expected[2] = 2; }
        if (phase <= 8u || phase == 13u)
            for (uint32_t c = 0; c < 3; ++c)
                ok &= histogram[c] == expected[c];
        else
            ok &= total == 11u;
        if (phase >= 9u && phase <= 12u)
            ok &= lit_row && lit_row->material_texture_configuration.IsValid()
               && lit_texture_count == 3u;
        if (phase == 9u)
        {
            const auto *model = registry->GetTypedRow<ssbo::ModelTemplateRow>(
                ::hgl::scene::GlobalSSBOType::ModelTemplatePool, lit_templates[0]);
            const auto *part = registry->GetTypedRow<ssbo::ModelPartRow>(
                ::hgl::scene::GlobalSSBOType::ModelPartPool, model->part_offset);
            ok &= lit_row && lit_row->material_texture_configuration_hash != placeholder_hash
               && part->texture_id == lit_row->material_texture_configuration.row_index;
        }
        if (phase == 13u)
        {
            VkDrawMeshTasksIndirectCommandEXT commands[4]{};
            auto *indirect = cull->GetIndirectCommandsBuffer();
            if (batches != 4u || !indirect
             || !ReadbackBuffer(world->Environment().GetGPUDevice(), indirect->GetVkBuffer(), 0,
                                sizeof(commands), commands))
                ok = false;
            else
                for (uint32_t i = 0; i < 4u; ++i)
                    ok &= commands[i].groupCountX > 0u
                       && commands[i].groupCountY == topology_bucket_counts[i]
                       && commands[i].groupCountZ == 1u;
            const auto *binding = world->RenderData().TemplateMaterials()->FindBinding(legacy_template_id);
            const auto *row = world->RenderData().RuntimeMaterials()->Get(EntityRow(probe));
            const auto *line_ref = line_probe ? line_probe->GetComponent<GPUModelRefComponent>() : nullptr;
            const auto *probe_ref = probe ? probe->GetComponent<GPUModelRefComponent>() : nullptr;
            const auto *line_binding = line_ref
                ? world->RenderData().TemplateMaterials()->FindBinding(line_ref->GetTemplateID()) : nullptr;
            ok &= binding && !binding->owns_gpu_rows && !binding->uses_instance_material
               && row && row->data_index_row == data[0].data_index
               && legacy_texture_id != 0u && legacy_pair_count == 1u
               && batches == 4u && line_bucket_count == 1u
               && line_ref && probe_ref && line_ref->GetTemplateID() != probe_ref->GetTemplateID()
               && line_binding && line_binding->groups.GetCount() == 1
               && line_binding->groups[0].primitive_type == PrimitiveType::Lines;
        }
        GLogInfo(u8"[GMM] GPU phase=%u buckets=%u parts=%u material_hist=%u,%u,%u expected=%u,%u,%u",
                 phase, batches, total, histogram[0], histogram[1], histogram[2],
                 expected[0], expected[1], expected[2]);
        return ok;
    }

    bool CheckPublishedFacts()
    {
        const EntityID id = models[2]->GetEntityID();
        const auto *model_ref = models[2]->GetComponent<GPUModelRefComponent>();
        const auto *gpu = world->EntityRenderState().EntityGPU().Row(id);
        const auto *main_ids = world->EntityRenderState().EntityRenderIDs().Row(0u, id.index);
        if (!model_ref || !gpu || !main_ids)
            return false;
        bool ok = EntityGPUTable::IsVisible(*gpu)
               && gpu->model_template_id == model_ref->GetTemplateID()
               && gpu->model_part_mask == model_ref->part_visibility_mask
               && main_ids->transform_id == world->Spatial().GetTransformByEntity(id).GetID()
               && main_ids->geometry_id == 0u;
        if (phase <= 8u || phase == 13u)
            ok &= main_ids->material_id == data[0].data_index;
        if (phase == 14u || phase == 16u)
        {
            const auto *shadow_ids = world->EntityRenderState().EntityRenderIDs().Row(1u, id.index);
            ok &= shadow_ids && *shadow_ids == *main_ids;
        }
        if (!ok)
            GLogError(u8"[GMM] published facts mismatch phase=%u", phase);
        return ok;
    }

    void Sample()
    {
        ValueArray<uint8_t> pixels;
        TextureReadbackInfo info;
        bool ok = ReadbackColorTarget(world->Environment().GetRenderTarget(), pixels, 0, &info) && !pixels.IsEmpty();
        if (ok)
        {
            for (uint32_t i = 0; i < 3; ++i)
            for (uint32_t p = 0; p < 3; ++p)
            {
                if ((phase == 3 && i == 2 && p == 1)
                 || (phase >= 9u && phase != 13u && i == 2u))
                    continue;
                int expected = p == 1 ? 1 : 0;
                const int actual = ReadColor(pixels, info, {ModelX(i) + PartX(p), 0.0f, 0.5f});
                if (actual != expected)
                {
                    GLogError(u8"[GMM] ROI phase=%u model=%u part=%u actual=%d expected=%d", phase, i, p, actual, expected);
                    ok = false;
                }
            }
            const int probe_color = phase == 2 && phase_samples > 0 ? 1
                : (phase == 2 || phase == 5 || phase == 6 || phase == 13) ? 2 : 0;
            ok &= ReadColor(pixels, info, {0.0f, 0.0f, 2.2f}) == probe_color;
            hash::FNV1aHasher64 hasher;
            hasher.AppendBytes(pixels.GetData(), pixels.GetCount());
            const uint64_t digest = hasher;
            if (phase_samples)
                ok &= phase == 2 && phase_samples == 1
                    ? digest != previous_hash : digest == previous_hash;
            previous_hash = digest;
            if (phase == 2 && phase_samples > 0)
            {
                const auto collect = world->GetSystem<RenderCollectSystem>();
                ok &= world->Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::EntityStructure) == row_update_revision;
                ok &= !world->Runner().GetMainFrameTopology().IsCollectCacheEnabled()
                   || (collect && collect->GetCollectCacheHits() > row_update_cache_hits);
            }
            if (phase == 0) baseline_hash = digest;
            if (phase == 0 && phase_samples > 0 && fallback_fixture)
                ok &= world->GetSystem<RenderCollectSystem>()->GetCollectCacheFallbacks() > fallback_count_before;
            if (phase == 1 && world->Runner().GetMainFrameTopology().IsCollectCacheEnabled())
            {
                const auto &snapshot = world->Runner().GetMainFrameTopology().Snapshot();
                ok &= snapshot.IsReady() && snapshot.GetStats().commits > invalidated_snapshot_commits;
            }
            if (phase == 1 || phase == 4 || phase == 7 || phase == 8) ok &= digest == baseline_hash;
            if (phase == 2 || phase == 3 || phase == 13) ok &= digest != baseline_hash;
            if (phase == 9) lit_hash = digest;
            if (phase == 10 || phase == 12) ok &= digest != lit_hash;
            if (phase == 11) ok &= digest == lit_hash;
            if (phase == 14) shadow_hash = digest;
            if (phase == 15) ok &= digest != shadow_hash;
            if (phase == 16) ok &= digest == shadow_hash;
            if (phase >= 14u)
            {
                ValueArray<uint8_t> depth;
                TextureReadbackInfo depth_info;
                auto shadows = world->GetSystem<MainLightShadowSystem>();
                if (!shadows || !ReadbackDepthTarget(shadows->GetCascadeRenderTarget(0u), depth, &depth_info)
                 || depth_info.format != PF_D32F)
                    ok = false;
                else
                {
                    hash::FNV1aHasher64 depth_hasher;
                    depth_hasher.AppendBytes(depth.GetData(), depth.GetCount());
                    uint32_t written = 0;
                    const auto *values = reinterpret_cast<const float *>(depth.GetData());
                    for (int i = 0; i < depth.GetCount() / int(sizeof(float)); ++i)
                        written += values[i] > 0.0f && values[i] < 1.0f;
                    GLogInfo(u8"[GMM] SHADOW phase=%u hash=%016llx written=%u",
                             phase, static_cast<unsigned long long>(uint64_t(depth_hasher)), written);
                    ok &= phase == 15u ? written == 0u : written > 0u;
                }
            }
            if (phase >= 9u && phase <= 11u)
            {
                ShaderProgram *program = nullptr;
                for (const auto &item : world->Runner().FrameCache().renderItems)
                    if (item->GetEntity() == models[2])
                        program = item->GetShaderProgram();
                if (phase == 9u) lit_program = program;
                ok &= program && (phase == 10u ? program != lit_program : program == lit_program);
            }
            GLogInfo(u8"[GMM] FRAME phase=%u sample=%u hash=%016llx", phase, phase_samples,
                     static_cast<unsigned long long>(digest));
            if (!phase_samples)
            {
                const auto &snapshot = world->Runner().GetMainFrameTopology().Snapshot();
                const auto &ledger = world->Runner().GetMainFrameTopology().Ledger();
                GLogInfo(u8"[GMM] CACHE_STATE steady=%d gpu=%d ready=%d items=%d/%u revision=%llu/%llu hits=%llu fallbacks=%llu",
                         world->Runner().FrameCache().is_collect_steady, ledger.GetLastGPUCullEngaged(),
                         snapshot.IsReady(), snapshot.GetItemCount(), snapshot.GetCollectedItemCount(),
                         static_cast<unsigned long long>(snapshot.GetTopologyRevision()),
                         static_cast<unsigned long long>(ledger.GetTopologyRevision()),
                         static_cast<unsigned long long>(world->GetSystem<RenderCollectSystem>()->GetCollectCacheHits()),
                         static_cast<unsigned long long>(world->GetSystem<RenderCollectSystem>()->GetCollectCacheFallbacks()));
            }
            ok &= CheckPublishedFacts();
            ok &= CheckGPU();
        }
        sample_ok = ok;
        if (!ok && !pixels.IsEmpty())
        {
            GLogError(u8"[GMM] Readback width=%u height=%u format=%u", info.width, info.height, uint32_t(info.format));
            if (const char *path = getenv("GMM_DUMP"))
                filesystem::SaveMemoryToFile(ToOSString(AnsiString(path)), pixels.GetData(), pixels.GetCount());
        }
        sample_done = true;
    }

    void Advance()
    {
        if (gmm_result.failed)
            return;
        if (!sample_ok)
        {
            Fail("GPU data or per-part pixel validation failed");
            return;
        }
        ++phase_samples;
        if (phase == 0u && phase_samples == 1u && world->Runner().GetMainFrameTopology().IsCollectCacheEnabled())
        {
            const auto &snapshot = world->Runner().GetMainFrameTopology().Snapshot();
            const auto *items = snapshot.GetItems();
            if (!snapshot.IsReady() || snapshot.GetItemCount() < 2 || !items)
            {
                Fail("cache fallback fixture requires a complete snapshot");
                return;
            }
            const auto &last = items[snapshot.GetItemCount() - 1];
            EntityID id;
            id.index = last.entity_index;
            id.generation = last.entity_generation;
            if (!world->GetEntity(id))
            {
                Fail("cache fallback fixture entity unavailable");
                return;
            }
            fallback_count_before = world->GetSystem<RenderCollectSystem>()->GetCollectCacheFallbacks();
            world->RenderData().GetMaterialRuntimePipelineTable().Clear(id);
            fallback_fixture = true;
            warmup = 2u;
        }
        if (phase == 2u && phase_samples == 1u)
        {
            const auto *row2 = registry->GetTypedRow<ssbo::EmissiveSurfaceRow>(
                data[2].ssbo_type, data[2].data_index);
            const auto *row1 = registry->GetTypedRow<ssbo::EmissiveSurfaceRow>(
                data[1].ssbo_type, data[1].data_index);
            if (!row2 || !row1)
            {
                Fail("material content rows unavailable");
                return;
            }
            original_row2 = *row2;
            row_update_revision = world->Runner().GetMainFrameTopology().Ledger().GetTopologyRevision(TopologyChange::EntityStructure);
            row_update_cache_hits = world->GetSystem<RenderCollectSystem>()->GetCollectCacheHits();
            if (!registry->Write(data[2].ssbo_type, data[2].data_index, *row1))
            {
                Fail("material row content update failed");
                return;
            }
            warmup = 2u;
        }
        if (phase_samples < 3u)
            return;
        phase_samples = 0;
        ++phase;
        warmup = 2u;
        auto *c = models[2]->GetComponent<GPUModelRefComponent>();
        if (phase == 1 && world->Runner().GetMainFrameTopology().IsCollectCacheEnabled())
        {
            auto &snapshot = world->Runner().GetMainFrameTopology().Snapshot();
            invalidated_snapshot_commits = snapshot.GetStats().commits;
            snapshot.Invalidate();
        }
        if (phase == 2)
        {
            MaterialData::MaterialDataAuthoringResource row;
            row = data[2];
            if (!world->RenderData().GetOrCreateMaterialData(probe)->SetDataResource(row))
            {
                Fail("material row switch rejected");
                return;
            }
        }
        if (phase == 3)
        {
            if (!registry->Write(data[2].ssbo_type, data[2].data_index, original_row2))
            {
                Fail("material row content restoration failed");
                return;
            }
            if (!world->RenderData().GetOrCreateMaterialData(probe)->SetDataResource(data[0]))
            {
                Fail("material row restoration rejected");
                return;
            }
            c->HidePart(1u);
        }
        if (phase == 4)
        {
            c->ShowAllParts();
        }
        if (phase == 5)
        {
            auto *probe_material = world->RenderData().GetOrCreateMaterialData(probe);
            probe_material->SetRecipe(recipes[2]);
            if (!probe_material->SetDataResource(data[2]))
            {
                Fail("probe recipe material row switch rejected");
                return;
            }
        }
        if (phase == 6) world->GetOrCreateGeometryData(probe)->SetPrimitiveAsset(&sphere_asset);
        if (phase == 7)
        {
            auto *probe_material = world->RenderData().GetOrCreateMaterialData(probe);
            probe_material->ClearRecipeOverride();
            if (!probe_material->SetDataResource(data[0]))
            {
                Fail("probe asset material row restoration rejected");
                return;
            }
            world->GetOrCreateGeometryData(probe)->SetPrimitiveAsset(&assets[0]);
        }
        if (phase == 8)
        {
            CheckPendingReplacement();
            if (gmm_result.failed)
                return;
            CheckFailedPublication();
            if (gmm_result.failed)
                return;
            if (core_only) { BeginLifecycle(); return; }
            for (auto &recipe : lit_recipes)
                if (TextureAsset *texture = BorrowRecipeTexture(recipe, 0))
                    texture->ClearAsyncRequest();
            auto streaming = world->GetSystem<TextureStreamingSystem>();
            streaming->SetEnabled(true);
            streaming->Update(0.0f);
            if (!mipmap_variants[0]->IsAsyncRequested())
            {
                Fail("mipmap race request was not submitted");
                return;
            }
            mipmap_raced_sync = GetManager<TextureManager>()->LoadTexture2D(
                mipmap_variants[0]->GetFilename(), false);
            if (!mipmap_raced_sync)
            {
                Fail("mipmap race sync load failed");
                return;
            }
        }
        if (phase == 9)
        {
            ReplaceWithLit(0u);
            if (gmm_result.failed)
                return;
            world->Spatial().SetEntityVisible(ground->GetEntityID(), true);
        }
        if (phase == 10 && !world->GetSystem<EnvironmentSystem>()->SetAmbientProvider("ambient_light_none"))
        {
            Fail("ambient provider switch rejected");
            return;
        }
        if (phase == 11 && !world->GetSystem<EnvironmentSystem>()->SetAmbientProvider("ambient_light_sh"))
        {
            Fail("ambient provider restoration rejected");
            return;
        }
        if (phase == 12)
        {
            ReplaceWithLit(1u);
            if (gmm_result.failed)
                return;
        }
        if (phase == 13)
        {
            c->SetTemplateBinding(template_id);
            world->Spatial().SetEntityVisible(ground->GetEntityID(), false);
            for (uint32_t i = 0u; i < 2u; ++i)
            {
                if (lit_models[i].IsReady()
                 && !ReleaseManagedModelTemplate(world, lit_models[i]))
                {
                    Fail("replacement template retirement rejected");
                    return;
                }
                lit_templates[i] = 0u;
            }
            InstallLegacyPartMaterialFixture();
            if (gmm_result.failed)
                return;
            line_probe = CreatePrimitive("LineTopologyProbe", {4.0f, 0.0f, 2.2f}, &line_asset);
            if (!line_probe)
            {
                Fail("line topology fixture creation failed");
                return;
            }
            MaterialData::MaterialDataAuthoringResource line_data;
            line_data = data[2];
            if (!world->RenderData().GetOrCreateMaterialData(line_probe)->SetDataResource(line_data))
            {
                Fail("line topology fixture material rejected");
                return;
            }
        }
        if (phase == 14)
        {
            world->DestroyEntity(line_probe->GetEntityID());
            line_probe = nullptr;
            RemoveLegacyPartMaterialFixture();
            if (gmm_result.failed)
                return;
            ReplaceWithLit(0u);
            if (gmm_result.failed)
                return;
            world->Spatial().SetEntityVisible(ground->GetEntityID(), true);
        }
        if (phase == 15) models[2]->GetComponent<ShadowProxy>()->SetCastShadow(false);
        if (phase == 16) models[2]->GetComponent<ShadowProxy>()->SetCastShadow(true);
        if (phase == 17)
        {
            c->SetTemplateBinding(template_id);
            if (!ReleaseManagedModelTemplate(world, lit_models[0]))
            {
                Fail("shadow template retirement rejected");
                return;
            }
            lit_templates[0] = 0u;
            world->Spatial().SetEntityVisible(ground->GetEntityID(), false);
            BeginLifecycle();
            if (gmm_result.failed)
                return;
        }
    }

    bool OnInit() override
    {
        world = GetECSContext();
        registry = GetManager<GlobalSSBOBufferRegistry>();
        if (!world || !registry) return false;
        initial_registry_generation = registry->GetInstanceGeneration();
        selfcheck = getenv("GMM_SELFCHECK") != nullptr;
        gmm_result.selfcheck = selfcheck;
        reverse_creation = getenv("GMM_REVERSE_CREATE") != nullptr;
        if (const char *value = getenv("GMM_CASE"))
        {
            core_only = strcmp(value, "core") == 0;
            if (!core_only && strcmp(value, "all") != 0)
                return false;
        }
        if (selfcheck && !core_only)
            world->GetSystem<TextureStreamingSystem>()->SetEnabled(false);
        if (selfcheck && !core_only)
        {
            auto *textures = GetManager<TextureManager>();
            if (!textures) return false;
            const OSString async_path = OS_TEXT("res/image/pbr/AlphaChecker/baseColor.Tex2D");
            for (uint32_t n = 0; n < 2; ++n)
            {
                const uint32_t i = reverse_creation ? 1u - n : n;
                // T2：入口返回句柄，本用例只在同一帧内使用解析出的临时借用。
                mipmap_variants[i] = textures->ResolveTextureAsset(
                    textures->CreateTextureAsset(async_path, i != 0u));
            }
            if (!mipmap_variants[0] || !mipmap_variants[1] || mipmap_variants[0] == mipmap_variants[1])
                return false;
            const OSString sync_path = OS_TEXT("res/image/pbr/AlphaChecker/white.Tex2D");
            Texture2D *sync[2]{};
            for (uint32_t n = 0; n < 2; ++n)
            {
                const uint32_t i = reverse_creation ? 1u - n : n;
                sync[i] = textures->LoadTexture2D(sync_path, i != 0u);
            }
            auto *sync_plain = sync[0];
            auto *sync_mip = sync[1];
            GLogInfo(u8"[GMM] MIPMAP sync plain=%p levels=%u generated=%p levels=%u",
                     sync_plain, sync_plain ? sync_plain->GetMipLevel() : 0u,
                     sync_mip, sync_mip ? sync_mip->GetMipLevel() : 0u);
            if (!sync_plain || !sync_mip || sync_plain == sync_mip
                || sync_plain->GetMipLevel() != 1 || sync_mip->GetMipLevel() != 9
                || textures->LoadTexture2D(sync_path, false) != sync_plain
                || textures->LoadTexture2D(sync_path, true) != sync_mip)
                return false;
            const OSString cube_path = OS_TEXT("res/image/Environments/sky_34_2k/sky_34_cubemap_2k/sky_34_cubemap_2k_irradiance.TexCube");
            Texture2D *face = nullptr;
            TextureCube *cube_texture = nullptr;
            if (reverse_creation)
            {
                cube_texture = textures->LoadTextureCube(cube_path);
                face = textures->LoadTexture2D(cube_path);
            }
            else
            {
                face = textures->LoadTexture2D(cube_path);
                cube_texture = textures->LoadTextureCube(cube_path);
            }
            if (!face || !cube_texture || static_cast<Texture *>(face) == cube_texture
                || textures->LoadTexture2D(cube_path) != face
                || textures->LoadTextureCube(cube_path) != cube_texture)
            {
                Fail("2D and cube texture caches were not isolated");
                return false;
            }
            // 业务层已没有「立即销毁一张已缓存纹理」的入口：缓存里的纹理只能走句柄
            // 退休（RetireTextureAsset + 提交凭据）。这里改为校验类别缓存互不串台，
            // 且重复加载稳定命中同一对象。
            if (textures->LoadTextureCube(cube_path) != cube_texture
                || textures->LoadTexture2D(cube_path) != face)
            {
                Fail("texture kind caches were not stable across reloads");
                return false;
            }
            GLogInfo(u8"[GMM] TEXTURE kind caches isolated");
        }
#if ULRE_ENABLE_PROFILING
        if (selfcheck)
            if (auto overlay = world->GetSystem<ProfOverlaySystem>())
                overlay->Disable();
#endif
        if (const char *value = getenv("GMM_FRAMES"))
        {
            const int limit = atoi(value);
            if (limit <= 0) return false;
            frame_limit = uint32_t(limit);
        }
        SetClearColor(Color4f(0.025f, 0.025f, 0.025f, 1.0f));
        world->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);
        auto environment = world->GetSystem<EnvironmentSystem>();
        if (!environment || !environment->SetAmbientProvider("ambient_light_sh"))
            return false;
        auto *ambient = environment->EditAmbientEnvInfo();
        if (!ambient) return false;
        ambient->sh[0] = {0.35f, 0.35f, 0.35f, 0.0f};
        environment->MarkAmbientEnvDirty();
        auto light = world->GetSystem<LightSystem>();
        if (!light) light = world->RegisterSystem<LightSystem>();
        light->SetMainLightDirection({0.55f, -0.75f, 0.8f});
        light->SetMainLightIntensity(2.0f);
        auto shadows = world->GetSystem<MainLightShadowSystem>();
        if (!shadows) shadows = world->RegisterSystem<MainLightShadowSystem>();
        CascadedShadowConfig shadow_config;
        shadow_config.cascade_count = 1;
        shadow_config.max_distance = 30.0f;
        shadow_config.split_distances[0] = 30.0f;
        shadow_config.use_custom_splits = true;
        shadow_config.c0_dynamic_overlay = false;
        shadow_config.bias_world = 0.01f;
        if (!shadows->EnableMainLightShadow(shadow_config, 512u)) return false;
        vertex_format = GeometryVertexFormat{{VertexSemantic::Position, VF_V3F}, {VertexSemantic::Normal, VF_V3F},
                                              {VertexSemantic::TexCoord, VF_V2F}};
        const GeometryAsset *cube_asset = GetGeometryAsset("geo:builtin:cube", &vertex_format);
        const GeometryAsset *sphere_geo_asset = GetGeometryAsset("geo:builtin:sphere_64", &vertex_format);
        GeometryAssetRegistry *geometry_registry = GetGeometryAssetRegistry();
        if (!cube_asset || !sphere_geo_asset || !geometry_registry) return false;
        cube = cube_asset->GetGeometry();
        sphere = sphere_geo_asset->GetGeometry();
        cube_handle = geometry_registry->HandleOf(cube_asset);
        if (!cube || !sphere || !cube_handle.IsValid()) return false;
        cube->EnsureMeshDrawParams(registry, GetDevice());
        sphere->EnsureMeshDrawParams(registry, GetDevice());
        const auto *solid = GetRecipe("rcp:pack(res):asset/recipe/Examples/Instancing/GPUModelMultiMaterial.Solid");
        const auto *double_sided = GetRecipe("rcp:pack(res):asset/recipe/Examples/Instancing/GPUModelMultiMaterial.DoubleSided");
        if (!solid || !double_sided) return false;
        for (uint32_t i = 0; i < 3; ++i)
        {
            if (!GetMaterialDataBinding("mtldata:pack(ShaderLibrary):asset/material_data/gpu_model_multi_material", i, data[i]))
                return false;
            recipes[i] = i == 1 ? *double_sided : *solid;
            assets[i] = PrimitiveAsset(cube, &recipes[i], PrimitiveType::Triangles);
            parts[i].geometry = cube;
            parts[i].material.can_cast_shadow = false;
            parts[i].local_bounds = cube->GetBoundingVolumes().aabb;
            parts[i].local_matrix = glm::translate(math::Matrix4f(1.0f), math::Vector3f(PartX(i), 0.0f, 0.0f))
                                  * glm::scale(math::Matrix4f(1.0f), math::Vector3f(0.65f, 0.55f, 0.8f));

            managed_parts[i].geometry_handle = cube_handle;
            managed_parts[i].local_matrix = parts[i].local_matrix;
            managed_parts[i].local_bounds = parts[i].local_bounds;
            managed_parts[i].material.can_cast_shadow = false;
            managed_parts[i].material.is_opaque = true;
            managed_parts[i].primitive_type = PrimitiveType::Triangles;
        }
        sphere_asset = PrimitiveAsset(sphere, &recipes[2], PrimitiveType::Triangles);
        line_asset = PrimitiveAsset(cube, &recipes[0], PrimitiveType::Lines);
        probe = CreatePrimitive("DynamicPrimitive", {0.0f, 0.0f, 2.2f}, &assets[0]);
        if (!world->RenderData().GetOrCreateMaterialData(probe)->SetDataResource(data[0]))
            return false;
        if (!GetMaterialDataBinding("mtldata:pack(ShaderLibrary):asset/material_data/dual_world_shadows", 0u, lit_data))
            return false;
        const char *lit_uris[]{
            "rcp:pack(res):asset/recipe/Examples/Instancing/GPUModelMultiMaterial.LitBrick",
            "rcp:pack(res):asset/recipe/Examples/Instancing/GPUModelMultiMaterial.LitConcrete"};
        for (uint32_t i = 0; i < 2; ++i)
        {
            const auto *recipe = GetRecipe(lit_uris[i]);
            if (!recipe) return false;
            lit_recipes[i] = *recipe;
            if (selfcheck && !core_only)
                if (TextureAsset *texture = BorrowRecipeTexture(lit_recipes[i], 0))
                    texture->FailAsyncLoad("GMM expected placeholder retry fixture");
        }
        const auto *ground_source = GetRecipe("rcp:pack(res):asset/recipe/Examples/Shadow/DualWorldShadows.Lit");
        if (!ground_source) return false;
        ground_recipe = *ground_source;
        ground_asset = PrimitiveAsset(cube, &ground_recipe, PrimitiveType::Triangles);
        ground = CreatePrimitive("ShadowReceiver", {0.0f, 0.0f, -0.12f}, &ground_asset);
        if (!world->RenderData().GetOrCreateMaterialData(ground)->SetDataResource(lit_data))
            return false;
        world->Spatial().GetTransformByEntity(ground->GetEntityID()).SetLocalScale({14.0f, 8.0f, 0.1f});
        world->Spatial().SetEntityVisible(ground->GetEntityID(), false);
        if (!world->EnsureCameraSystem()) return false;
        camera_entity = world->CreateEntity<Entity>("MainCamera");
        auto *camera = world->GetOrCreateCamera(camera_entity);
        camera->control_mode = CameraControlMode::ViewModel;
        camera->target = {0.0f, 0.0f, 0.8f};
        camera->distance = 12.0f;
        camera->yaw = 90.0f;
        camera->pitch = -12.0f;
        camera->is_main_camera = true;
        camera->matrix_dirty = true;
        camera->viewport_info = GetViewportInfo();
        return true;
    }

    void ClearReadbackHook()
    {
        if (!world)
            return;
        if (auto *rt = dynamic_cast<SwapchainRenderTarget *>(world->Environment().GetRenderTarget()))
            rt->SetInFrameReadbackHook({});
    }

public:
    bool ReleaseOwnedTrees(AnsiString &io_reason) override
    {
        io_reason.Clear();
        if (release_completed)
            return release_cleanup_ok;
        if (!world)
            return true;

        auto *device = GetDevice();
        auto *graphics = GetGraphicsContext();
        if (!device || !graphics)
        {
            LatchFailure("world close requires a live device and graphics context");
            io_reason = AnsiString("device or graphics context unavailable");
            return false;
        }

        const bool admissions_closed = !device->AreAdmissionsOpen();
        const bool quiesce_proven = device->IsQuiesceProven();
        const bool device_lost = device->IsDeviceLost();
        const bool registry_same = registry && graphics->GetGlobalSSBOBufferRegistry() == registry
            && registry->GetInstanceGeneration() == initial_registry_generation;
        GLogInfo(u8"[GMM] RETIRE pre admissions_closed=%d quiesce_proven=%d device_lost=%d registry_same=%d",
                 admissions_closed ? 1 : 0, quiesce_proven ? 1 : 0, device_lost ? 1 : 0, registry_same ? 1 : 0);
        if (!admissions_closed || !quiesce_proven || device_lost || !registry_same)
        {
            LatchFailure("world close requires host-proven quiescence and an unchanged registry");
            io_reason = AnsiString("pre-close gate not satisfied");
            return false;
        }

        auto *templates = registry->GetPool(scene::GlobalSSBOType::ModelTemplatePool);
        auto *part_pool = registry->GetPool(scene::GlobalSSBOType::ModelPartPool);
        if (!templates || !part_pool)
        {
            LatchFailure("world close registry pools unavailable");
            io_reason = AnsiString("registry pools unavailable");
            return false;
        }

        if (!ReleaseManagedMaterials())
        {
            io_reason = AnsiString("managed material release failed");
            return false;
        }

        const auto report = world->Close();
        GLogInfo(u8"[GMM] RETIRE world status=%s stage=%s lost=%d",
                 DeviceCloseStatusName(report.status), DeviceCloseStageName(report.stage),
                 report.device_lost ? 1 : 0);
        if (report.status != DeviceCloseStatus::Closed || report.device_lost)
        {
            LatchFailure("world close did not reach a normal terminal state");
            io_reason = AnsiString("world close not terminal: ") + report.reason;
            return false;
        }

        release_completed = true;
        release_cleanup_ok = true;
        if (registry->GetInstanceGeneration() != initial_registry_generation)
        {
            GLogInfo(u8"[GMM] RETIRE pools registry_changed=1");
            LatchFailure("registry changed during world close");
            return true;
        }

        const uint32_t templates_active = templates->GetActiveCount();
        const uint32_t templates_reserved = templates->GetReservedRowCount();
        const uint32_t parts_active = part_pool->GetActiveCount();
        const uint32_t parts_reserved = part_pool->GetReservedRowCount();
        GLogInfo(u8"[GMM] RETIRE pools templates_active=%u templates_reserved=%u parts_active=%u parts_reserved=%u",
                 templates_active, templates_reserved, parts_active, parts_reserved);
        if (templates_active != templates_reserved || parts_active != parts_reserved)
        {
            LatchFailure("world retirement left owned GPU templates or parts");
            return true;
        }
        gmm_result.retirement_verified = true;
        return true;
    }

private:
    void OnPreTick(double) override
    {
        ++frame;
        if (gmm_result.failed)
        {
            ClearReadbackHook();
            return;
        }
        if (sample_done)
        {
            sample_done = false;
            Advance();
            if (gmm_result.failed)
            {
                ClearReadbackHook();
                return;
            }
        }
        if (phase >= 17u)
        {
            RunLifecycle();
            if (gmm_result.failed)
            {
                ClearReadbackHook();
                return;
            }
        }
        else if (!template_id)
        {
            ModelTemplateBuildStatus status;
            const uint32_t pending = BuildMultiMaterialModelTemplate(registry, world, parts, 3u, &status);
            if (pending || status != ModelTemplateBuildStatus::Pending)
            {
                Fail("unprepared material must not publish a template");
                ClearReadbackHook();
                return;
            }
            if (EnsureManagedMaterials())
            {
                if (!Publish() && gmm_result.failed)
                {
                    ClearReadbackHook();
                    return;
                }
            }
            else if (gmm_result.failed)
            {
                ClearReadbackHook();
                return;
            }
        }
        if (gmm_result.failed)
        {
            ClearReadbackHook();
            return;
        }
        if (frame >= frame_limit)
        {
            if (selfcheck && !gmm_result.render_complete)
                Fail("frame budget exhausted before acceptance completed");
            if (!gmm_result.failed)
                hgl::app::RequestAppExit(0);
            else
                ClearReadbackHook();
        }
    }

    void OnTick(double) override
    {
        if (gmm_result.failed)
            return;
        if (selfcheck && template_id && phase < 17u)
        {
            if (!core_only && phase >= 9u && !mipmap_checked)
            {
                if (!mipmap_variants[0]->IsReady() || !mipmap_variants[1]->IsReady())
                    return;
                auto *textures = GetManager<TextureManager>();
                auto *plain = mipmap_variants[0]->GetTexture();
                auto *generated = mipmap_variants[1]->GetTexture();
                const OSString &path = mipmap_variants[0]->GetFilename();
                if (!textures || !mipmap_raced_sync || plain != mipmap_raced_sync
                    || plain == generated || plain->GetMipLevel() != 1
                    || generated->GetMipLevel() != 9
                    || textures->FindTextureByFilename(path, false) != plain
                    || textures->FindTextureByFilename(path, true) != generated
                    || textures->LoadTexture2D(path, false) != plain
                    || textures->LoadTexture2D(path, true) != generated)
                {
                    Fail("mipmap variants were not isolated");
                    return;
                }
                mipmap_checked = true;
                GLogInfo(u8"[GMM] MIPMAP variants ready");
            }
            if (phase >= 9u)
            {
                const TextureAsset *first  = BorrowRecipeTexture(lit_recipes[0], 0);
                const TextureAsset *second = BorrowRecipeTexture(lit_recipes[1], 0);

                if (!first || !second || !first->IsReady() || !second->IsReady())
                    return;
            }
            if (warmup) { --warmup; return; }
            auto *rt = dynamic_cast<SwapchainRenderTarget *>(world->Environment().GetRenderTarget());
            if (!rt)
            {
                Fail("self-check requires a swapchain");
                return;
            }
            rt->SetInFrameReadbackHook([this]() { Sample(); });
        }
    }
};

int os_main(int argc, os_char **argv)
{
    gmm_result = GMMResult{};
    const int result = RunFramework<GPUModelMultiMaterialApp>(
        OS_TEXT("GPU multi-material model regression"), argc, argv, 1280, 720);
    if (result != 0)
        return result;
    if (gmm_result.failed)
        return 1;
    if (gmm_result.selfcheck)
    {
        if (!gmm_result.render_complete || !gmm_result.retirement_verified)
            return 1;
        GLogInfo(u8"[GMM] CHECKS_COMPLETE stages, pending publication, routes, cache replay and GPU retirement");
    }
    return 0;
}
