#pragma once

#include<hgl/mtl/MtlIncludes.h>

// SerializedVertexEntry —— 仅 ShaderGen 生成侧使用的顶点条目中间表示。
// 顶点数据统一走 Vertex 集 SSBO；使用方仅剩 ShaderGen 编译链与回归门工具。

#include<vulkan/vulkan.h>
#include<hgl/render/contracts/VertexAttribDef.h>

namespace hgl::mtl{

struct SerializedVertexEntry
{
    VkFormat        format;
    ::hgl::render::VertexSemantic  semantic;

    bool operator==(const SerializedVertexEntry &rhs) const noexcept
    {
        return format == rhs.format && semantic == rhs.semantic;
    }
};

}//namespace hgl::mtl
