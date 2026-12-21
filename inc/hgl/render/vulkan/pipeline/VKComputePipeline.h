#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/type/String.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

class ShaderProgram;

/**
 * Compute Pipeline类
 * 用于管理计算着色器管线
 */
class ComputePipeline
{
    VkDevice device;
    AnsiString name;
    VkPipeline pipeline;
    VkPipelineLayout pipeline_layout;
    bool owns_pipeline_layout=false;    ///< true：析构时一并销毁 pipeline_layout（专用 layout）

private:

    friend class Device;

    ComputePipeline(const AnsiString &n, VkDevice dev, VkPipeline p, VkPipelineLayout pl, const bool owns_pl=false)
    {
        name = n;
        device = dev;
        pipeline = p;
        pipeline_layout = pl;
        owns_pipeline_layout = owns_pl;
    }

public:

    /**
     * @brief 析构只对**创建者与登记了它的管理器**开放。
     *
     * 创建走 `Device::CreateComputePipeline`，销毁走
     * `ShaderProgramManager::DestroyComputePipeline`（借用中会被拒绝；设备未证明
     * 静默时改为 park + 凭据退休）。业务层 `delete` 会绕过身份表与在飞保活。
     */
    friend class ::hgl::scene::ShaderProgramManager;

    virtual ~ComputePipeline();

    const AnsiString &GetName() const { return name; }
    operator VkPipeline() { return pipeline; }
    VkPipelineLayout GetPipelineLayout() const { return pipeline_layout; }
};//class ComputePipeline

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
