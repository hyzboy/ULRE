#include<hgl/render/vulkan/VkContractAliases.h>
#include<hgl/render/vulkan/Device.h>

namespace hgl::render::vulkan{
DeviceMemory *Device::CreateMemory(VkImage image,const MemoryPropertyFlags flag, const ObjectNameBuilder &name, const std::source_location &loc)
{
    VkMemoryRequirements memReqs;

    vkGetImageMemoryRequirements(attr->device,image,&memReqs);

    DeviceMemory *mem=CreateMemoryInternal(memReqs,flag,0,name,loc,true);

    if(!mem)return(nullptr);

    if(!mem->BindImage(image))
    {
        delete mem;
        return(nullptr);
    }

    return(mem);
}
}//namespace hgl::render::vulkan
