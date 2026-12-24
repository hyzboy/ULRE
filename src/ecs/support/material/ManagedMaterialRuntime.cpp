#include <hgl/ecs/support/material/ManagedMaterialRuntime.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/material/MaterialVariantTable.h>
#include <hgl/ecs/support/render/WorldRenderData.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/MaterialRuntimeBinding.h>
#include <hgl/scene/vulkan/assets/TextureAsset.h>
#include <hgl/scene/module/TextureManager.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/MaterialResolver.h>
#include <hgl/mtl/ScenePassProfileResolver.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <hgl/type/String.h>

namespace hgl::ecs
{
    namespace
    {
        const ::hgl::mtl::MaterialRecipe *ResolveManagedRecipeFallback(
            ::hgl::mtl::MaterialRecipe &recipe)
        {
            ::hgl::mtl::NormalizeRecipe(recipe);
            if (recipe.fallback_error_kind != ::hgl::mtl::MaterialErrorKind::None)
                return &recipe;

            ::hgl::mtl::ResolvedMaterial definition{};
            if (::hgl::mtl::ResolveMaterialFromRecipe(recipe, definition))
            {
                const auto kind = ::hgl::mtl::ClassifyMaterialResourceError(definition, recipe);
                if (kind != ::hgl::mtl::MaterialErrorKind::None)
                    ::hgl::mtl::BuildFallbackMaterialRecipe(recipe, kind);
            }
            return &recipe;
        }

        ManagedMaterialStatus CheckManagedMaterialPayloads(
            const ::hgl::scene::TextureManager *texture_manager,
            const ::hgl::mtl::MaterialRecipe &recipe)
        {
            for (const auto &binding : recipe.textures)
            {
                if (binding.resource_id.empty())
                    continue;
                const ::hgl::scene::TextureAsset *asset = texture_manager
                    ? texture_manager->ResolveTextureAssetByResourceId(binding.resource_id.c_str())
                    : nullptr;
                if (!asset)
                    return ManagedMaterialStatus::Failed;
                if (asset->IsReady())
                    continue;
                const auto state = asset->GetPayloadState();
                if (state == hgl::PayloadState::LoadFailed)
                    continue;
                if (state == hgl::PayloadState::MetaOnly || state == hgl::PayloadState::Loading)
                    return ManagedMaterialStatus::Pending;
                return ManagedMaterialStatus::Pending;
            }
            return ManagedMaterialStatus::Ready;
        }

        ManagedMaterialStatus PrepareManagedMaterialImpl(
            ECSContext *context,
            const ManagedMaterialInput &input,
            ManagedMaterialRuntime &out)
        {
            out = ManagedMaterialRuntime{};
            if (!context || !input.recipe || !input.vertex_format)
            {
                MLogErrorF(ECSMaterial, "[ManagedMaterial] invalid recipe/vertex format input");
                return ManagedMaterialStatus::Failed;
            }

            out.world_identity = context->RenderData().GetWorldIdentity();
            ::hgl::scene::GraphicsContext *graphics =
                context->Environment().GetGraphicsContext();
            MaterialRuntimeTable *runtime = context->RenderData().RuntimeMaterials();
            MaterialVariantTable *variants = context->RenderData().Variants();
            if (!graphics || !runtime || !variants)
            {
                out.world_identity = nullptr;
                return ManagedMaterialStatus::Failed;
            }

            ::hgl::mtl::MaterialRecipe effective = *input.recipe;
            ResolveManagedRecipeFallback(effective);

            const ManagedMaterialStatus payloads = CheckManagedMaterialPayloads(
                graphics->GetTextureManager(), effective);
            if (payloads != ManagedMaterialStatus::Ready)
            {
                out.status = payloads;
                if (payloads == ManagedMaterialStatus::Pending)
                    out.world_identity = nullptr;
                return payloads;
            }

            const ::hgl::scene::GlobalSSBOBinding material_binding =
                input.material_binding.IsValid() ? input.material_binding
                                                 : ::hgl::scene::GlobalSSBOBinding{};
            const uint32_t data_index = material_binding.IsValid()
                ? material_binding.data_index : 0u;
            const AnsiString &ambient_name =
                context->Environment().GetAmbientProviderName();
            const char *ambient = ambient_name.IsEmpty()
                ? ::hgl::mtl::kAmbientLightProviderNone : ambient_name.c_str();
            const uint64_t build_context =
                ::hgl::mtl::HashMaterialProgramBuildContext(
                    input.primitive_type,
                    ::hgl::scene::ProjectMaterialVertexInputFacts(*input.vertex_format),
                    graphics->GetPhysicalDeviceProfile(),
                    input.purpose,
                    ambient);
            const uint64_t recipe_hash =
                ::hgl::scene::HashMaterialRuntimeRecipe(effective, material_binding);
            const MaterialRuntimeKey key{build_context, recipe_hash, data_index};
            const MaterialRuntimeRowID row_id = runtime->Intern(key);
            if (row_id == INVALID_MATERIAL_RUNTIME_ROW_ID)
            {
                out.world_identity = nullptr;
                return ManagedMaterialStatus::Failed;
            }

            MaterialRuntimeRow *row = runtime->GetMutable(row_id);
            if (!row)
            {
                runtime->Release(row_id);
                out.world_identity = nullptr;
                return ManagedMaterialStatus::Failed;
            }
            row->material_ssbo_binding = material_binding;
            row->recipe_hash = recipe_hash;
            MaterialRuntimeTable::VerifyWrittenRecipeHash(
                *row, recipe_hash, "PrepareManagedMaterial");
            if (row->cached_effective_recipe_hash == 0u)
            {
                row->cached_normalized_recipe = effective;
                row->cached_effective_recipe = effective;
                row->cached_effective_recipe_hash = recipe_hash;
            }
            if (row->data_index_row == uint32_t(-1))
                row->data_index_row = data_index;

            const uint32_t generation = runtime->GetGeneration(row_id);
            if (generation == 0u)
            {
                runtime->Release(row_id);
                out.world_identity = nullptr;
                return ManagedMaterialStatus::Failed;
            }
            if (variants->Intern(VariantKeyOf(key)) == INVALID_MATERIAL_VARIANT_ID)
            {
                runtime->Release(row_id);
                out = ManagedMaterialRuntime{};
                out.world_identity = nullptr;
                return ManagedMaterialStatus::Failed;
            }
            out.row = row_id;
            out.generation = generation;
            out.status = ManagedMaterialStatus::Ready;
            return ManagedMaterialStatus::Ready;
        }
    }

    ManagedMaterialStatus PrepareManagedMaterial(
        ECSContext *context,
        const ManagedMaterialInput &input,
        ManagedMaterialRuntime &out)
    {
        return PrepareManagedMaterialImpl(context, input, out);
    }

    bool ReleaseManagedMaterial(ECSContext *context, ManagedMaterialRuntime &material)
    {
        if (!context || !material.IsReady())
            return false;
        if (material.world_identity != context->RenderData().GetWorldIdentity())
        {
            MLogErrorF(ECSMaterial, "[ManagedMaterial] release rejected for another world");
            return false;
        }
        MaterialRuntimeTable *runtime = context->RenderData().RuntimeMaterials();
        if (!runtime || !runtime->Get(material.row)
         || runtime->GetGeneration(material.row) != material.generation)
        {
            MLogErrorF(ECSMaterial, "[ManagedMaterial] release rejected for stale row={}",
                       material.row);
            return false;
        }
        runtime->Release(material.row);
        material = ManagedMaterialRuntime{};
        return true;
    }
}
