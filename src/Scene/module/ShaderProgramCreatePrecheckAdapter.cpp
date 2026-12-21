#include <hgl/scene/module/ShaderProgramCreatePrecheckAdapter.h>
#include <hgl/mtl/ShaderBuildContext.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::scene
{
    ShaderProgramCreatePrecheckDecision RunShaderProgramCreatePrecheck(const ::hgl::mtl::ShaderBuildContext *ctx,
                                                             const AnsiString &material_name,
                                                             ShaderProgramCreatePrecheckResult &out_result)
    {
        out_result.shader_map = nullptr;

        if (!ctx)
        {
            MLogErrorF(SceneModule,"[ShaderProgramPrecheck] null build spec: name={}", material_name.c_str());
            return ShaderProgramCreatePrecheckDecision::Abort;
        }

        const ::hgl::mtl::ShaderCreateInfoMap &sci_map = ctx->GetShaderMap();
        if (sci_map.GetCount() < 2)
        {
            MLogErrorF(SceneModule,"[ShaderProgramPrecheck] incomplete shader map: name={} count={}",
                      material_name.c_str(), sci_map.GetCount());
            return ShaderProgramCreatePrecheckDecision::Abort;
        }

        if (!ctx->GetStageShader(::hgl::render::ShaderStage::Fragment))
        {
            MLogErrorF(SceneModule,"[ShaderProgramPrecheck] fragment stage missing: name={}", material_name.c_str());
            return ShaderProgramCreatePrecheckDecision::Abort;
        }

        out_result.shader_map = &sci_map;
        return ShaderProgramCreatePrecheckDecision::Proceed;
    }
}
