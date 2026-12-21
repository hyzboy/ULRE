#pragma once

#include<vulkan/vulkan.h>
#include<hgl/render/contracts/VertexAttribDef.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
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
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
