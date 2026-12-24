#include <hgl/ecs/support/material/ManagedModelTemplate.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/material/ModelTemplateMaterialTable.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/GeometryAsset.h>
#include <hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/vulkan/assets/ModelTemplateManager.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>
#include <utility>

namespace hgl::ecs
{
    ModelTemplateBuildStatus PrepareManagedModelTemplate(
        ECSContext *context,
        const ManagedModelPartInput *parts,
        const uint32_t part_count,
        ManagedModelTemplate &out)
    {
        out = ManagedModelTemplate{};
        out.status = ModelTemplateBuildStatus::Failed;
        if (!context || !parts || part_count == 0u)
        {
            MLogErrorF(ECSMaterial, "[ManagedModelTemplate] invalid definition context/parts/count");
            return ModelTemplateBuildStatus::Failed;
        }

        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        scene::GlobalSSBOBufferRegistry *registry =
            graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        scene::GeometryAssetRegistry *geometry_registry =
            graphics ? graphics->GetGeometryAssetRegistry() : nullptr;
        if (!graphics || !registry || !geometry_registry)
        {
            MLogErrorF(ECSMaterial, "[ManagedModelTemplate] graphics/registry unavailable");
            return ModelTemplateBuildStatus::Failed;
        }

        hgl::ManagedArray<scene::GeometryAssetRegistry::GeometryBorrow> borrows;
        hgl::ValueArray<scene::Geometry *> geometries;
        if (!geometries.Reserve(static_cast<int>(part_count)))
            return ModelTemplateBuildStatus::Failed;

        for (uint32_t p = 0u; p < part_count; ++p)
        {
            const ManagedModelPartInput &input = parts[p];
            if (!input.geometry_handle.IsValid())
            {
                MLogErrorF(ECSMaterial, "[ManagedModelTemplate] invalid geometry handle at part={}", p);
                return ModelTemplateBuildStatus::Failed;
            }
            auto borrow = geometry_registry->BorrowGeometry(input.geometry_handle);
            if (!borrow)
            {
                MLogErrorF(ECSMaterial, "[ManagedModelTemplate] stale geometry handle at part={}", p);
                return ModelTemplateBuildStatus::Failed;
            }
            scene::GeometryAsset *asset = borrow.Get();
            if (!asset || !asset->GetGeometry())
            {
                out.status = ModelTemplateBuildStatus::Pending;
                return ModelTemplateBuildStatus::Pending;
            }
            if (!borrows.Create(std::move(borrow)))
                return ModelTemplateBuildStatus::Failed;
            geometries.Add(asset->GetGeometry());
        }

        const bool uses_instance_material = parts[0].uses_instance_material;
        for (uint32_t p = 1u; p < part_count; ++p)
            if (parts[p].uses_instance_material != uses_instance_material)
                return ModelTemplateBuildStatus::Failed;

        hgl::ValueArray<ModelTemplatePartInput> raw_parts;
        if (!raw_parts.Reserve(static_cast<int>(part_count)))
            return ModelTemplateBuildStatus::Failed;
        for (uint32_t p = 0u; p < part_count; ++p)
        {
            ModelTemplatePartInput raw;
            raw.geometry = geometries[static_cast<int>(p)];
            raw.geometry_handle = parts[p].geometry_handle;
            raw.local_matrix = parts[p].local_matrix;
            raw.local_bounds = parts[p].local_bounds;
            if (raw.local_bounds.IsEmpty())
                raw.local_bounds = raw.geometry->GetBoundingVolumes().aabb;
            raw.material = parts[p].material;
            raw.primitive_type = parts[p].primitive_type;
            raw_parts.Add(raw);
        }

        ModelTemplateBuildStatus build_status = ModelTemplateBuildStatus::Failed;
        const uint32_t template_id = BuildMultiMaterialModelTemplate(
            registry, context, raw_parts.GetData(), part_count, &build_status,
            uses_instance_material);
        out.status = build_status;
        if (build_status != ModelTemplateBuildStatus::Ready
            || template_id == scene::ssbo::kInvalidModelTemplateID)
        {
            if (build_status == ModelTemplateBuildStatus::Ready)
                out.status = ModelTemplateBuildStatus::Failed;
            return out.status;
        }

        out.handle = registry->GetModelTemplateHandle(template_id);
        if (!out.handle.IsValid()
            || registry->ResolveModelTemplateID(out.handle) != template_id)
        {
            MLogErrorF(ECSMaterial, "[ManagedModelTemplate] published handle is stale for row={}", template_id);
            if (scene::ModelTemplateManager::CanRetireModelTemplate(registry, template_id))
                DestroyMultiMaterialModelTemplate(registry, context, template_id,
                                                  registry->GetModelTemplateHandle(template_id));
            out = ManagedModelTemplate{};
            return ModelTemplateBuildStatus::Failed;
        }
        out.template_id = template_id;
        out.world_identity = context->RenderData().GetWorldIdentity();
        out.status = ModelTemplateBuildStatus::Ready;
        return ModelTemplateBuildStatus::Ready;
    }

    bool ReleaseManagedModelTemplate(ECSContext *context, ManagedModelTemplate &model)
    {
        if (!context || !model.IsReady())
            return false;
        if (model.world_identity != context->RenderData().GetWorldIdentity())
        {
            MLogErrorF(ECSMaterial, "[ManagedModelTemplate] release rejected for another world");
            return false;
        }
        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        scene::GlobalSSBOBufferRegistry *registry =
            graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!registry)
            return false;
        if (!DestroyMultiMaterialModelTemplate(registry, context, model.template_id, model.handle))
            return false;
        model = ManagedModelTemplate{};
        return true;
    }
}
