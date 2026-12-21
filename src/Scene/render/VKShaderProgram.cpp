#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/contracts/ShaderStageDef.h>
#include<hgl/mtl/ShaderBuildContext.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<cstdint>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::render::vulkan{

::hgl::render::vulkan::ShaderProgram::ShaderProgram(const AnsiString &n,const hgl::mtl::ShaderBuildContext *ctx)
{
    name=n;
    geometry=ctx->GetPrimitiveType();
    requires_recipe_runtime_rows=ctx->RequiresRecipeRuntimeRows();
    requires_recipe_payload_row=ctx->RequiresRecipePayloadRow();
    program_key=ctx->GetProgramLink().BuildKey();

    // mesh 化后无 VBO 顶点输入布局（VS 遗留 vertex_input 已删）
    shader_maps=new ::hgl::render::vulkan::ShaderModuleMap;

    MLogVerboseF(SceneRender,"[ShaderProgramLifecycle] ctor ptr=0x{:x} name={}",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this)),
                name.c_str());
}

::hgl::render::vulkan::ShaderProgram::~ShaderProgram()
{
    MLogVerboseF(SceneRender,"[ShaderProgramLifecycle] dtor ptr=0x{:x} name={}",
                static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(this)),
                name.c_str());
    delete shader_maps;             //不用SAFE_CLEAR是因为这个一定会有
}

const VkPipelineLayout ::hgl::render::vulkan::ShaderProgram::GetPipelineLayout()const
{
    return pipeline_layout;
}

}//namespace hgl::render::vulkan
