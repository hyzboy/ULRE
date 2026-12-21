#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/render/vulkan/VK.h>
#include<hgl/type/String.h>
#include<hgl/type/Smart.h>
#include<hgl/render/vulkan/VKShaderModuleMap.h>
#include <hgl/mtl/ShaderProgramKey.h>
#include<hgl/log/Log.h>
#include<unordered_set>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::mtl
{
    class ShaderBuildContext;
}

namespace hgl::render::vulkan{

class GPUBuffer;

using ShaderStageCreateInfoList=ValueArray<VkPipelineShaderStageCreateInfo>;

/**
 * 材质程序<br>
 * 用于管理shader，提供DescriptorSetLayoutCreater.
 * 在材质需要用到UBO.SSBO数据情况下，Material不能被用于渲染，需要一个MaterialInstance来提供数据才能进行渲染。所以一般情况下，不使用Material进行渲染。<br>
 */
class ShaderProgram
{
    OBJECT_LOGGER

    AnsiString name;

    PrimitiveType geometry;                       ///<图元类型

    ShaderModuleMap *shader_maps;

    /// 材质是否需要 per-instance 运行时数据行（见 ShaderBuildContext 同名字段）
    bool requires_recipe_runtime_rows = false;

    /// 程序是否读 payload 行（`MTL_ROW`）——决定 recipe 是否必须有
    /// `material_ssbo_binding`。纯纹理材质为 false（只走 `MTL_TEX`）。
    /// 见 ShaderBuildContext 同名字段注释。
    bool requires_recipe_payload_row = false;
    ::hgl::mtl::ShaderProgramKey program_key;

    ShaderStageCreateInfoList shader_stage_list;

    VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;   ///<共享全局 pipeline layout(设备级单例,不拥有)

private:

    friend class ::hgl::scene::ShaderProgramManager;

    ShaderProgram(const AnsiString &,const ::hgl::mtl::ShaderBuildContext *);

    /**
     * @brief 析构只对**登记了它的管理器**开放。
     *
     * `ShaderProgram` 的销毁会连带拆 shader module 与管线布局引用，且必须发生在
     * 借用归零、提交凭据证明到位之后。业务层直接 `delete` 一个 program 会绕过
     * 身份表：句柄仍存活、缓存仍命中，而载荷已经没了。释放入口只有
     * `ShaderProgramManager::Release/RetireShaderProgram`。
     *
     * `AutoDelete` 必须在这里：创建路径用 `AutoDelete<ShaderProgram>` 承载
     * 「登记失败即回滚」的所有权。
     */
    friend class AutoDelete<ShaderProgram>;

    virtual ~ShaderProgram();

public:

    const   AnsiString &                        GetName                 ()const{return name;}
    const   bool                                    RequiresRecipeRuntimeRows    ()const{return requires_recipe_runtime_rows;}

    const   bool                                    RequiresRecipePayloadRow     ()const{return requires_recipe_payload_row;}
    const   ::hgl::mtl::ShaderProgramKey &             GetProgramKey          ()const{return program_key;}

    const   PrimitiveType &                     GetPrimitiveType        ()const{return geometry;}

    const   ShaderStageCreateInfoList &         GetStageList            ()const{return shader_stage_list;}

    const   VkPipelineLayout                    GetPipelineLayout       ()const;

public:


};//class ShaderProgram

using ShaderProgramSet=std::unordered_set<ShaderProgram *>;
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
