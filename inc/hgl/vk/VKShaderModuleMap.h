#pragma once

#include<hgl/vk/VKShaderModule.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk{

class ShaderModuleMap:public UnorderedMap<VkShaderStageFlagBits,const ShaderModule *>
{
public:

    using UnorderedMap<VkShaderStageFlagBits,const ShaderModule *>::UnorderedMap;
    ~ShaderModuleMap()=default;

    bool Add(const ShaderModule *sm);
};//class ShaderModuleMap:public Map<VkShaderStageFlagBits,const ShaderModule *>
}//namespace hgl::vk

#include<hgl/vk/VkCompat.h>
