#pragma once

#include<hgl/render/vulkan/VKShaderModule.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

class ShaderModuleMap:public UnorderedMap<VkShaderStageFlagBits,const ShaderModule *>
{
public:

    using UnorderedMap<VkShaderStageFlagBits,const ShaderModule *>::UnorderedMap;
    ~ShaderModuleMap()=default;

    bool Add(const ShaderModule *sm);
};//class ShaderModuleMap:public Map<VkShaderStageFlagBits,const ShaderModule *>
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
