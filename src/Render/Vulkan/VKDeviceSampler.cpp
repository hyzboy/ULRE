#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKSampler.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{
Sampler *Device::CreateSampler(VkSamplerCreateInfo *sci)
{
    static VkSamplerCreateInfo default_sampler_create_info=
    {
        VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        nullptr,
        0,
        VK_FILTER_LINEAR,
        VK_FILTER_LINEAR,
        VK_SAMPLER_MIPMAP_MODE_LINEAR,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        0.0f,
        false,
        1.0f,
        false,
        VK_COMPARE_OP_NEVER,
        0.0f,
        0.0f,
        VK_BORDER_COLOR_INT_OPAQUE_BLACK,//VK_BORDER_COLOR_FLOAT_TRANSPARENT_BLACK,
        false
    };

    if(!sci)
        sci=&default_sampler_create_info;

    VkSampler sampler;

    sci->sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;

    if(vkCreateSampler(attr->device,sci,nullptr,&sampler)!=VK_SUCCESS)
        return(nullptr);

    // 泄漏台账的唯一登记点（c22-sampler）：登记必须与创建同处，
    // 否则绕过管理器创建的采样器对审计完全不可见（旧实现由管理器事后补登）。
    const AnsiString name = AnsiString("Sampler_") + AnsiString::numberOf((uint64_t)(uintptr_t)sampler);
    TrackObject(VK_OBJECT_TYPE_SAMPLER, (uint64_t)(uintptr_t)sampler, name);

    return(new Sampler(attr->device,sampler));
}

}//namespace hgl::render::vulkan
