#ifndef HGL_GRAPH_VULKAN_SAMPLER_INCLUDE
#define HGL_GRAPH_VULKAN_SAMPLER_INCLUDE

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{
class Device;

class Sampler
{
    VkDevice device;
    VkSampler sampler;

protected:

    friend class Device;
    friend class ::hgl::scene::SamplerManager;

    Sampler(VkDevice dev,VkSampler s)
    {
        device=dev;
        sampler=s;
    }

    /**
     * @brief 析构只对**创建者与登记了它的管理器**开放。
     *
     * 采样器在 GraphicsContext 初始化时一次性建好并活到设备销毁；业务层
     * delete 一个采样器会让描述符里留下已失效的 VkSampler，而身份簿仍认为
     * 它在世。释放入口只有 SamplerManager::Release(Sampler*)（借用中推迟）。
     */
    ~Sampler();

public:

    operator VkSampler(){return sampler;}
    operator const VkSampler()const{return sampler;}
};//class Sampler
}//namespace hgl::render::vulkan
#endif//HGL_GRAPH_VULKAN_SAMPLER_INCLUDE
