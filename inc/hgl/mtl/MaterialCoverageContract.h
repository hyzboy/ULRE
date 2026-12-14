#pragma once

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {}

#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/mtl/CanonicalShaderContract.h>
#include <hgl/mtl/PassProfile.h>
#include <string>

namespace hgl::mtl
{
    enum class MaterialCoverageMode : uint8
    {
        None = 0,
        AlphaTest,
        Dither,
        AlphaTestDither
    };

    struct MaterialCoverageContract
    {
        MaterialCoverageMode mode = MaterialCoverageMode::None;
        float alpha_cutoff = 0.5f;
        bool requires_alpha_evaluation = false;
        InterStageSemanticMask required_semantics = 0;
        bool requires_material_data = false;
        bool requires_texture = false;
    };

    bool BuildMaterialCoverageContract(
        const mtl::ResolvedMaterial &definition,
        const mtl::MaterialRecipe &recipe,
        const PassProfileRequest &render_template_request,
        ShaderProgramPurpose purpose,
        MaterialCoverageContract &out_contract) noexcept;
}
