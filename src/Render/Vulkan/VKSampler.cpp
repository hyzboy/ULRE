#include<hgl/render/vulkan/VKSampler.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{
Sampler::~Sampler()
{
    Device *owner = Device::FromDevice(device);
    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_SAMPLER, (uint64_t)(uintptr_t)sampler);

    vkDestroySampler(device,sampler,nullptr);
}
}//namespace hgl::render::vulkan
