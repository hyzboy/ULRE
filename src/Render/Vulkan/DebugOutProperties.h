#include<hgl/type/ValueArray.h>
#include<vulkan/vulkan.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

inline void debug_out(const char *front,const hgl::ValueArray<VkLayerProperties> &layer_properties)
{
    const int property_count=layer_properties.GetCount();

    if(property_count<=0)return;

    const VkLayerProperties *lp=layer_properties.GetData();

    for(int i=0;i<property_count;i++)
    {
        MLogInfoF(Vulkan,"{} Layer Propertyes [{}] : {} [spec: {}.{}.{}, impl: {}.{}.{}] desc: {}",
                 front, i, lp->layerName,
                 VK_VERSION_MAJOR(lp->specVersion),
                 VK_VERSION_MINOR(lp->specVersion),
                 VK_VERSION_PATCH(lp->specVersion),
                 VK_VERSION_MAJOR(lp->implementationVersion),
                 VK_VERSION_MINOR(lp->implementationVersion),
                 VK_VERSION_PATCH(lp->implementationVersion),
                 lp->description);
        ++lp;
    }
}

inline void debug_out(const char *front,const hgl::ValueArray<VkExtensionProperties> &extension_properties)
{
    const int extension_count=extension_properties.GetCount();

    if(extension_count<=0)return;

    const VkExtensionProperties *ep=extension_properties.GetData();
    for(int i=0;i<extension_count;i++)
    {
        MLogInfoF(Vulkan,"{} Extension Propertyes [{}] : {} ver: {}.{}.{}",
                 front, i, ep->extensionName,
                 VK_VERSION_MAJOR(ep->specVersion),
                 VK_VERSION_MINOR(ep->specVersion),
                 VK_VERSION_PATCH(ep->specVersion));
        ++ep;
    }
}
}//namespace hgl::render::vulkan
