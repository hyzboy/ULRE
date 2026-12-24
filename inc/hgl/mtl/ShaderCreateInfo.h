#pragma once

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {}

#include <hgl/render/contracts/ShaderStageDef.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/String.h>
#include <hgl/shader/ShaderSemanticTypes.h>
#include<hgl/log/Log.h>

namespace hgl::render { struct SPVData; }

namespace hgl{namespace mtl
{
    using hgl::render::SPVData;

class ShaderCreateInfo
{
    OBJECT_LOGGER

public:

    /** 释放 `SPVData` 的回调。SPV 内存归编译器插件所有，所以释放必须由生成器提供；
     *  发行形态（ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）没有生成器 ⇒ 该指针为 null，
     *  此时 `spv_data` 恒为 null（只走 `cached_spv_data` 路径）。 */
    using SPVReleaser = void (*)(::hgl::render::SPVData *);

private:

    static SPVReleaser spv_releaser;

protected:

    ::hgl::render::ShaderStage shader_stage;                      ///<着色器阶段

    shader::ShaderSource final_shader;

    ::hgl::render::SPVData *spv_data;
    ValueArray<uint32> cached_spv_data;

protected:

    bool CompileToSPV();
    bool CompileToSPVWithDiagnostic(AnsiString &out_diagnostic);

public:

    const ::hgl::render::ShaderStage GetShaderStage()const{return shader_stage;}

public:

    explicit ShaderCreateInfo(::hgl::render::ShaderStage stage);
    virtual ~ShaderCreateInfo();

    /** 由生成器在安装接缝时装上；传 nullptr 即卸载。 */
    static void SetSPVReleaser(SPVReleaser releaser){spv_releaser=releaser;}

    const shader::ShaderSource &GetFinalGLSL()const{return final_shader;}
    void SetFinalGLSL(const shader::ShaderSource &glsl){final_shader=glsl;}
    void SetFinalGLSL(const shader::ShaderSourceView glsl){final_shader.Assign(glsl);}
    void SetFinalGLSL(const char *glsl){final_shader.Assign(glsl);}

    bool CompileFinalGLSLToSPV();                ///< 直接编译 final_shader 到 SPV

    /** 同 `CompileFinalGLSLToSPV`，但失败时把 glslang 的原始报错留在
     *  `out_diagnostic`（成功时清空）。刻意不合并进上面那个签名：发行形态的
     *  `ShaderProgramManager` 也调用 `CompileFinalGLSLToSPV`，改签名等于改 ABI。 */
    bool CompileFinalGLSLToSPVWithDiagnostic(AnsiString &out_diagnostic);

    bool SetCachedSPVData(const void *data, size_t byte_size);
    bool HasSPVData() const;
    const uint32 *GetSPVData()const;
    const size_t GetSPVSize()const;
};//class ShaderCreateInfo
}}//namespace hgl::mtl
