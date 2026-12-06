#include <hgl/graph/module/SamplerManager.h>
#include <hgl/vk/VKDevice.h>
#include <cstdint>

namespace hgl::graph{

GRAPH_MODULE_CONSTRUCT(SamplerManager)
{
}

Sampler *SamplerManager::CreateSampler(VkSamplerCreateInfo *sci)
{
    auto dev = GetDevice();

    if (!dev)
        return nullptr;

    // sci 为 nullptr 时由设备侧使用其默认预设：本层不注入任何默认值，
    // 保证「预设行为不变」（调用方给什么就用什么）。
    Sampler *sampler = dev->CreateSampler(sci);

    if (!sampler)
        return nullptr;

    const AnsiString name = "Sampler_" + AnsiString::numberOf((uint64_t)(uintptr_t)sampler);
    VkSampler vk_sampler = *sampler;
    dev->TrackObject(VK_OBJECT_TYPE_SAMPLER, (uint64_t)(uintptr_t)vk_sampler, name);

    // 登记失败要回滚：否则采样器已创建却无人持有，泄漏一个 VkSampler。
    if (Add(sampler) < 0)
    {
        delete sampler;
        return nullptr;
    }

    return sampler;
}

}//namespace hgl::graph
