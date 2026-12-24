// ShaderCreateInfo 里唯一必须由生成器提供的部分：把 final GLSL 交给 glslang 插件。
// 其余成员（构造/析构/缓存 SPV 装载）在 src/MtlData/ShaderCreateInfo.cpp，
// 属纯数据面，发行形态也要用。
#include<hgl/mtl/ShaderCreateInfo.h>
#include<hgl/ShaderCompilerAPI.h>

#include<hgl/mtl/MtlIncludes.h>
namespace hgl{namespace mtl{

namespace
{
    void FreeSPVDataReleaser(::hgl::render::SPVData *spv_data)
    {
        ::hgl::render::FreeSPVData(spv_data);
    }
}//namespace

bool ShaderCreateInfo::CompileFinalGLSLToSPV()
{
    if(final_shader.IsEmpty()||final_shader.ContainsNul())
        return(false);

    if(!CompileToSPV())
        return(false);

    return(true);
}

bool ShaderCreateInfo::CompileFinalGLSLToSPVWithDiagnostic(AnsiString &out_diagnostic)
{
    out_diagnostic.Clear();

    if(final_shader.IsEmpty())
    {
        out_diagnostic = "generated GLSL is empty";
        return(false);
    }

    if(final_shader.ContainsNul())
    {
        out_diagnostic = "generated GLSL contains embedded NUL";
        return(false);
    }

    if(!CompileToSPVWithDiagnostic(out_diagnostic))
        return(false);

    // 成功即清空，调用方不必自己区分「没失败」与「没写」。
    out_diagnostic.Clear();
    return(true);
}

bool ShaderCreateInfo::CompileToSPV()
{
    cached_spv_data.Clear();
    if(spv_data)
    {
        ::hgl::render::FreeSPVData(spv_data);
        spv_data=nullptr;
    }

    spv_data=::hgl::render::CompileShader(uint32_t(shader_stage),final_shader.View());

    if(!spv_data)
        return(false);

    return(true);
}

bool ShaderCreateInfo::CompileToSPVWithDiagnostic(AnsiString &out_diagnostic)
{
    cached_spv_data.Clear();
    if(spv_data)
    {
        ::hgl::render::FreeSPVData(spv_data);
        spv_data=nullptr;
    }

    spv_data=::hgl::render::CompileShader(uint32_t(shader_stage),final_shader.View(),&out_diagnostic);

    if(!spv_data)
        return(false);

    return(true);
}

void InstallShaderCreateInfoSPVReleaser()
{
    ShaderCreateInfo::SetSPVReleaser(FreeSPVDataReleaser);
}

void UninstallShaderCreateInfoSPVReleaser()
{
    ShaderCreateInfo::SetSPVReleaser(nullptr);
}

}}//namespace hgl::mtl
