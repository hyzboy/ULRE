#include<hgl/render/vulkan/VKShaderModuleMap.h>
#include<hgl/render/vulkan/VKShaderModule.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
bool ShaderModuleMap::Add(const ShaderModule *sm)
{
    if(!sm)return(false);

    const VkShaderStageFlagBits stage=sm->GetStage();

    if(this->ContainsKey(stage))return(false);

    return UnorderedMap<VkShaderStageFlagBits,const ShaderModule *>::Add(stage,sm);
}
}//namespace hgl::render::vulkan
