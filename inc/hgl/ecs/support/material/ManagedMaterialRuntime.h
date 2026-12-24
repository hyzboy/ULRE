#pragma once

#include <hgl/ecs/support/material/MaterialRuntimeTable.h>
#include <hgl/mtl/CanonicalShaderContract.h>
#include <hgl/render/contracts/PrimitiveType.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <cstdint>

namespace hgl::mtl
{
    struct MaterialRecipe;
}

namespace hgl::scene
{
    struct GeometryVertexFormat;
}

namespace hgl::ecs
{
    class ECSContext;

    enum class ManagedMaterialStatus : uint8_t
    {
        Ready,
        Pending,
        Failed
    };

    struct ManagedMaterialInput
    {
        const hgl::mtl::MaterialRecipe *recipe = nullptr;
        hgl::scene::GlobalSSBOBinding material_binding{};
        const hgl::scene::GeometryVertexFormat *vertex_format = nullptr;
        hgl::render::PrimitiveType primitive_type = hgl::render::PrimitiveType::Triangles;
        hgl::mtl::ShaderProgramPurpose purpose = hgl::mtl::ShaderProgramPurpose::ForwardColor;
    };

    /// Value-only runtime material row prepared without creating a seed entity.
    struct ManagedMaterialRuntime
    {
        MaterialRuntimeRowID row = INVALID_MATERIAL_RUNTIME_ROW_ID;
        uint32_t generation = 0;
        const void *world_identity = nullptr;
        ManagedMaterialStatus status = ManagedMaterialStatus::Failed;

        bool IsReady() const
        {
            return status == ManagedMaterialStatus::Ready
                && row != INVALID_MATERIAL_RUNTIME_ROW_ID
                && generation != 0u && world_identity != nullptr;
        }
    };

    /// Register or acquire the shared runtime row for a recipe/binding. Pending means
    /// required texture payloads are still loading; Failed means the definition or
    /// context is invalid. No row reference is retained unless Ready is returned.
    ManagedMaterialStatus PrepareManagedMaterial(
        ECSContext *context,
        const ManagedMaterialInput &input,
        ManagedMaterialRuntime &out);

    /// Release the reference held by a prepared runtime row. The row may stay alive
    /// while model template bindings still own it. Wrong-world or stale values fail.
    bool ReleaseManagedMaterial(ECSContext *context, ManagedMaterialRuntime &material);
}
