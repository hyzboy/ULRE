#include<hgl/render/vulkan/pipeline/VKComputePipeline.h>
#include<hgl/render/vulkan/Device.h>
#include<cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

ComputePipeline::~ComputePipeline()
{
    // 追踪表必须与物理销毁一一配对；否则设备销毁时会把这些已销毁对象当成残留
    // 报告（假阳性），真实泄漏反而被淹没。
    Device *owner = Device::FromDevice(device);

    if(pipeline)
    {
        if(owner)
            owner->UntrackObject(VK_OBJECT_TYPE_PIPELINE,(uint64_t)(uintptr_t)pipeline);

        vkDestroyPipeline(device, pipeline, nullptr);
    }

    // 专用 layout（CreateComputePipeline owns_pipeline_layout=true）随管线销毁；
    // 共享全局 layout 由 ShaderProgramManager 单例持有并自行注销，这里不动。
    if(owns_pipeline_layout && pipeline_layout!=VK_NULL_HANDLE)
    {
        if(owner)
            owner->UntrackObject(VK_OBJECT_TYPE_PIPELINE_LAYOUT,(uint64_t)(uintptr_t)pipeline_layout);

        vkDestroyPipelineLayout(device, pipeline_layout, nullptr);
    }
}

}//namespace hgl::render::vulkan
