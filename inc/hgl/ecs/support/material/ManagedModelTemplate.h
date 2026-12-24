#pragma once

#include <hgl/core/ResourceHandle.h>
#include <hgl/ecs/support/material/ModelTemplateBuilder.h>
#include <hgl/math/geometry/BoundingVolumes.h>
#include <hgl/math/Matrix.h>
#include <cstdint>

namespace hgl::ecs
{
    class ECSContext;

    /// Managed model part: callers submit geometry identities and material facts;
    /// the manager borrows/stabilizes the geometry, fills missing local bounds and
    /// publishes the template only after every dependency is ready.
    struct ManagedModelPartInput
    {
        hgl::GeometryHandle geometry_handle{};
        hgl::math::Matrix4f local_matrix{1.0f};
        hgl::math::AABB local_bounds;
        MultiMaterialPartInput material{};
        hgl::render::PrimitiveType primitive_type = hgl::render::PrimitiveType::Triangles;
        /// true: one layout/topology group whose material facts come from the host entity.
        /// false: explicit material runtime rows carried by the template groups.
        bool uses_instance_material = false;
    };

    /// Value-only prepared template identity. The owning world context performs
    /// retirement; this handle is not a mutable path or a seed entity.
    struct ManagedModelTemplate
    {
        hgl::ModelTemplateHandle handle{};
        uint32_t template_id = 0u;
        ModelTemplateBuildStatus status = ModelTemplateBuildStatus::Failed;
        const void *world_identity = nullptr;

        bool IsReady() const
        {
            return status == ModelTemplateBuildStatus::Ready
                && template_id != 0u && handle.IsValid() && world_identity != nullptr;
        }
    };

    /// Prepare or observe readiness without creating model entities. Missing/deferred
    /// dependencies return Pending with no partial template; invalid/stale identities
    /// or failed publication return Failed. Repeating the same prepared definition is
    /// safe; callers decide whether to retain a ready value.
    ModelTemplateBuildStatus PrepareManagedModelTemplate(
        ECSContext *context,
        const ManagedModelPartInput *parts,
        uint32_t part_count,
        ManagedModelTemplate &out);

    /// Request retirement of a prepared template through the management path.
    /// The value is cleared only when retirement was accepted. Wrong-world, live
    /// consumer, stale identity or row-state failures keep the value for retry.
    bool ReleaseManagedModelTemplate(ECSContext *context, ManagedModelTemplate &model);
}
