#pragma once

#include<vulkan/vulkan.h>
#include<hgl/graph/contracts/VertexAttribDef.h>
#include<hgl/vk/VkCompatGraphTypes.h>

namespace hgl::vk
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
}//namespace hgl::vk

#include<hgl/vk/VkCompat.h>
