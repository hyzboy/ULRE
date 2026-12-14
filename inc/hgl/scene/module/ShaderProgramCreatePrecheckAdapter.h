#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/type/String.h>

namespace hgl::mtl
{
    class ShaderCreateInfoMap;
    class ShaderBuildContext;
}

namespace hgl::scene
{


    enum class ShaderProgramCreatePrecheckDecision
    {
        Abort,
        Proceed
    };

    struct ShaderProgramCreatePrecheckResult
    {
        const ::hgl::mtl::ShaderCreateInfoMap *shader_map = nullptr;
    };

    ShaderProgramCreatePrecheckDecision RunShaderProgramCreatePrecheck(const ::hgl::mtl::ShaderBuildContext *ctx,
                                                             const AnsiString &material_name,
                                                             ShaderProgramCreatePrecheckResult &out_result);
}
