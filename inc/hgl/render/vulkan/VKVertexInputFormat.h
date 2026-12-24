#pragma once

#include<vulkan/vulkan.h>
#include<hgl/render/contracts/VertexAttribDef.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::vulkan
{
    struct VertexInputFormat
    {
        VertexSemantic semantic;
        VkFormat    format;
        uint        vec_size;
        uint        stride;

        const char *        name;
        int                 binding;
    };//struct VertexInputFormat

    using VIF=VertexInputFormat;
}//namespace hgl::vulkan

#include<hgl/render/vulkan/VkFwd.h>
