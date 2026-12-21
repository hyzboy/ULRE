#pragma once
#include<hgl/type/String.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{
template<typename T>
inline hgl::String<T> VkUUID2String(const hgl::uint8 *pipelineCacheUUID)
{
    constexpr const size_t UUID_SIZE=16;

    String<T> uuid_string;

    T *hstr=uuid_string.Resize(UUID_SIZE*2);

    DataToLowerHexStr(hstr,pipelineCacheUUID,UUID_SIZE);

    return uuid_string;
}
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
