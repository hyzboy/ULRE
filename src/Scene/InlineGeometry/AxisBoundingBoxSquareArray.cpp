#include "InlineGeometryCommon.h"

namespace hgl::scene::inline_geometry
{
    using namespace hgl::math;

    Geometry *CreateAxis(GeometryCreater *pc,const AxisCreateInfo *aci)
    {
        if(!pc||!aci)return(nullptr);

        if(!pc)return(nullptr);

        if(!pc->Init("Axis",6,0))   // 非索引几何：无 IBO（gl_VertexIndex 直通）
            return(nullptr);

        auto vertex = pc->GetTypedArrayView<::hgl::render::vulkan::TypedArrayView3f>(::hgl::render::VAN::Position);
        auto color  = pc->GetTypedArrayView<::hgl::render::vulkan::TypedArrayView4f>(::hgl::render::VAN::Color);

        if(!vertex.IsValid()||!color.IsValid())
            return(nullptr);

        const float s=aci->size;

        vertex->Write(0,0,0);color->Write(aci->color[0]);
        vertex->Write(s,0,0);color->Write(aci->color[0]);
        vertex->Write(0,0,0);color->Write(aci->color[1]);
        vertex->Write(0,s,0);color->Write(aci->color[1]);
        vertex->Write(0,0,0);color->Write(aci->color[2]);
        vertex->Write(0,0,s);color->Write(aci->color[2]);

        return pc->CreateWithAABB(
            math::Vector3f(0,0,0),
            math::Vector3f(s,s,s));
    }

    Geometry *CreateBoundingBox(GeometryCreater *pc,const BoundingBoxCreateInfo *cci)
    {
        const float points[]={  -0.5,-0.5, 0.5,     0.5,-0.5,0.5,   0.5,-0.5,-0.5,  -0.5,-0.5,-0.5,
                                -0.5, 0.5, 0.5,     0.5, 0.5,0.5,   0.5, 0.5,-0.5,  -0.5, 0.5,-0.5};

        const uint32 indices[]={
            0,1,    1,2,    2,3,    3,0,
            4,5,    5,6,    6,7,    7,4,
            0,4,    1,5,    2,6,    3,7
        };

        if(!pc)return(nullptr);

        if(!pc->Init("BoundingBox",8,24,::hgl::render::vulkan::IndexType::U32))
            return(nullptr);

        pc->SetMeshletBuildEnabled(false);

        if(!pc->WriteVertexAttribBuffer(::hgl::render::VAN::Position,VF_V3F,points))
            return(nullptr);

        if(cci->color_type!=BoundingBoxCreateInfo::ColorType::NoColor)
        {
            RANGE_CHECK_RETURN_NULLPTR(cci->color_type);

            auto color = pc->GetTypedArrayView<::hgl::render::vulkan::TypedArrayView4f>(::hgl::render::VAN::Color);

            if(color.IsValid())
            {
                if(cci->color_type==BoundingBoxCreateInfo::ColorType::SameColor)
                    color->RepeatWrite(cci->color[0],8);
                else
                if(cci->color_type==BoundingBoxCreateInfo::ColorType::VertexColor)
                    color->Write(cci->color,8);
            }
        }

        if(!pc->WriteIBO<uint32>(indices))
            return nullptr;

        return pc->CreateWithAABB(
            math::Vector3f(-0.5,-0.5,-0.5),
            math::Vector3f(0.5,0.5,0.5));
    }

    Geometry *CreateSqaureArray(GeometryCreater *pc,const uint row,const uint col)
    {
        if(!pc)return(nullptr);
        if(row==0||col==0)return(nullptr);
        if (row>=255||col>=255)return(nullptr); //顶点坐标使用 uint8

        const uint numberVertices=(row+1)*(col+1);
        const uint numberIndices=row*col*6;

        if(!pc->Init("SquareArray",numberVertices,numberIndices,::hgl::render::vulkan::IndexType::U32))
            return(nullptr);

        {
            auto vertex = pc->GetTypedArrayView<::hgl::render::vulkan::TypedArrayView2u8>(::hgl::render::VAN::Position);  //顶点坐标使用 uint8

            if(!vertex.IsValid())
                return(nullptr);

            for(uint i=0;i<=row;i++)
                for(uint j=0;j<=col;j++)
                {
                    vertex->Write(j,i);
                    pc->RecordMeshletPosition(static_cast<float>(j), static_cast<float>(i), 0.0f);
                }
        }

        {
            auto ib_map = pc->GetIndexAccessor<uint16>();

            uint16 *tp=ib_map;

            for(uint i=0;i<row;i++)
                for(uint j=0;j<col;j++)
                {
                    const uint16 v0=(i  )*(col+1)+(j  );
                    const uint16 v1=(i  )*(col+1)+(j+1);
                    const uint16 v2=(i+1)*(col+1)+(j+1);
                    const uint16 v3=(i+1)*(col+1)+(j  );
                    *tp=v0;++tp;
                    *tp=v2;++tp;
                    *tp=v1;++tp;
                    *tp=v0;++tp;
                    *tp=v3;++tp;
                    *tp=v2;++tp;
                }
        }

        return pc->CreateWithAABB(
            math::Vector3f(0,0,0),
            math::Vector3f(col,row,0));
    }
} // namespace
