#pragma once

#include <hgl/scene/assets/GeometryAssetSpec.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::render::vulkan { class Device; }

namespace hgl::scene
{
    class BufferManager;
    class Geometry;

    struct VertexNormalFormatDesc
    {
        VertexNormalFormat format;
        VkFormat           vk_format;
    };

    inline constexpr VertexNormalFormatDesc VertexNormalFormatTable[] =
    {
        { VertexNormalFormat::V2UN8,  VF_V2UN8  },
        { VertexNormalFormat::V2HF,   VF_V2HF   },
        { VertexNormalFormat::V3F,    VF_V3F    },
        { VertexNormalFormat::V3SN16, VF_V3SN16 },
    };

    inline VkFormat ToVkFormat(VertexNormalFormat format)
    {
        for (const VertexNormalFormatDesc &desc : VertexNormalFormatTable)
            if (desc.format == format)
                return desc.vk_format;
        return VF_V2UN8;
    }

    Geometry *CreateGeometryFromSpec(::hgl::render::vulkan::Device *device,
                                    BufferManager *bm,
                                    const GeometryAssetSpec &spec,
                                    const GeometryVertexFormat *gvf_override = nullptr);
}
