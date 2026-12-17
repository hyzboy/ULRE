#include<hgl/log/LogModules.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/graph/contracts/ShaderStageDef.h>
#include<hgl/mtl/ShaderBuildContext.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<cstdint>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::vk{

vk::ShaderProgram::ShaderProgram(const AnsiString &n,const hgl::mtl::ShaderBuildContext *ctx)
{
    name=n;
    geometry=ctx->GetPrimitiveType();
    requires_recipe_runtime_rows=ctx->RequiresRecipeRuntimeRows();
    requires_recipe_payload_row=ctx->RequiresRecipePayloadRow();
    program_key=ctx->GetProgramLink().BuildKey();

    // mesh 化后无 VBO 顶点输入布局（VS 遗留 vertex_input 已删）
    shader_maps=new vk::ShaderModuleMap;

    MLogVerbose(SceneRender, u8"[ShaderProgramLifecycle] ctor ptr=0x%llx name=%s",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this)),
                name.c_str());
}

vk::ShaderProgram::~ShaderProgram()
{
    MLogVerbose(SceneRender, u8"[ShaderProgramLifecycle] dtor ptr=0x%llx name=%s",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this)),
                name.c_str());
    delete shader_maps;             //不用SAFE_CLEAR是因为这个一定会有
}

const VkPipelineLayout vk::ShaderProgram::GetPipelineLayout()const
{
    return pipeline_layout;
}

}//namespace hgl::vk
