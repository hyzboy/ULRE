#include<hgl/render/vulkan/pipeline/VKPipeline.h>
#include<hgl/render/vulkan/pipeline/VKPipelineResolver.h>
#include<hgl/render/vulkan/Device.h>
#include<cstdint>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
Pipeline::~Pipeline()
{
    MLogDebugF(Vulkan,"[Pipeline::~Pipeline] Destroying Pipeline '{}' (VkPipeline=0x{:x}, Pipeline*=0x{:x})",
              name.c_str(), (unsigned long long)(uintptr_t)pipeline, (unsigned long long)(uintptr_t)this);

    Device *owner = Device::FromDevice(device);
    if (owner)
    {
        const PipelineReleaseResult result = PipelineResolver::ReleaseFinalPipeline(owner, pipeline);
        if (result == PipelineReleaseResult::Destroyed)
        {
            MLogDebugF(Vulkan,"[Pipeline::~Pipeline]   VkPipeline 0x{:x} reached ref 0 and was destroyed",
                      (unsigned long long)(uintptr_t)pipeline);
        }
        else if (result == PipelineReleaseResult::StillReferenced)
        {
            MLogDebugF(Vulkan,"[Pipeline::~Pipeline]   VkPipeline 0x{:x} still referenced by other Pipeline wrappers",
                      (unsigned long long)(uintptr_t)pipeline);
        }
        else // NotFound
        {
            owner->UntrackObject(VK_OBJECT_TYPE_PIPELINE, (uint64_t)(uintptr_t)pipeline);
            vkDestroyPipeline(device, pipeline, nullptr);
            MLogDebugF(Vulkan,"[Pipeline::~Pipeline]   Destroyed unmanaged Pipeline '{}'", name.c_str());
        }
    }
    else
    {
        MLogWarningF(Vulkan,"[Pipeline::~Pipeline]   WARNING: Device owner is NULL for Pipeline '{}', destroying handle directly", name.c_str());
        vkDestroyPipeline(device, pipeline, nullptr);
    }
}
}//namespace hgl::render::vulkan
