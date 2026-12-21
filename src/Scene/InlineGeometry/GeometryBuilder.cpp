#include<hgl/scene/geo/GeometryBuilder.h>
#include<hgl/scene/geo/VKGeometry.h>

namespace hgl::scene::inline_geometry
{
    GeometryBuilder::GeometryBuilder(GeometryCreater *pc)
        : creater(pc)
    {
        if(!pc)
            return;

        // 绑定 TypedArrayView 到 VertexAttribBuffer
        ::hgl::render::vulkan::VertexAttribBuffer *vab;
        const int32_t vertex_offset = pc->GetVertexOffset();
        const uint32_t vertex_count = pc->GetVertexCount();

        vab = pc->GetVertexAttribBuffer(::hgl::render::VAN::Position);
        if(vab)
        {
            // 位置压缩分派：RG16i（R16G16_SINT）→ int16×2；否则 V3F
            if(vab->GetFormat() == VK_FORMAT_R16G16_SINT)
                accessor_position_2i16.Bind(vab, vertex_offset, vertex_count);
            else
                accessor_position.Bind(vab, vertex_offset, vertex_count);
        }

        vab = pc->GetVertexAttribBuffer(::hgl::render::VAN::Normal);
        if(vab)
        {
            // 压缩格式分派：RG8（R8G8_UNORM）→ uint8 量化；RG16F → 半浮点；V3F → 3f
            if(vab->GetFormat() == VK_FORMAT_R8G8_UNORM)
                accessor_normal_2u8.Bind(vab, vertex_offset, vertex_count);
            else if(vab->GetFormat() == VK_FORMAT_R16G16_SFLOAT)
                accessor_normal_2hf.Bind(vab, vertex_offset, vertex_count);
            else
                accessor_normal.Bind(vab, vertex_offset, vertex_count);
        }

        vab = pc->GetVertexAttribBuffer(::hgl::render::VAN::Tangent);
        if(vab && vab->GetFormat() == VK_FORMAT_R32G32B32A32_SFLOAT)
            accessor_tangent_4f.Bind(vab, vertex_offset, vertex_count);   // 切线唯一格式 V4F（含 w）

        vab = pc->GetVertexAttribBuffer(::hgl::render::VAN::TexCoord);
        if(vab)
        {
            // UV 压缩格式分派：RG16F（R16G16_SFLOAT）→ half×2；否则 V2F
            if(vab->GetFormat() == VK_FORMAT_R16G16_SFLOAT)
                accessor_texcoord_2hf.Bind(vab, vertex_offset, vertex_count);
            else
                accessor_texcoord.Bind(vab, vertex_offset, vertex_count);
        }
    }

    GeometryBuilder::~GeometryBuilder()
    {
        // TypedArrayView 自动管理生命周期，无需手动清理
    }
}
