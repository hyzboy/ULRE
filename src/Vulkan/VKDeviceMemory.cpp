#include<hgl/vk/VkContractAliases.h>
#include<hgl/vk/Device.h>

namespace hgl::vk{
DeviceMemory *Device::CreateMemory(VkImage image,const MemoryPropertyFlags flag, const ObjectNameBuilder &name, const std::source_location &loc)
{
    VkMemoryRequirements memReqs;

    vkGetImageMemoryRequirements(attr->device,image,&memReqs);

    DeviceMemory *mem=CreateMemory(memReqs,flag,name,loc);

    if(!mem)return(nullptr);

    if(!mem->BindImage(image))
    {
        delete mem;
        return(nullptr);
    }

    return(mem);
}
}//namespace hgl::vk
