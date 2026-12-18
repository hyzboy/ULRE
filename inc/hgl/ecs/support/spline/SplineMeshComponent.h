#pragma once

#include<hgl/curve/CurveDocument.h>
#include<hgl/curve/CurvePath.h>
#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/scene/geo/InlineGeometry.h>

namespace hgl::ecs
{
    /// 逻辑层 SplineMesh 描述：曲线数据 + 变形参数 + 分段数，供示例/编辑器/物理代理共享。
    struct SplineMeshComponent
    {
        uint32_t source_id = 0u;
        uint32_t mesh_id = 0u;
        uint32_t section_count = 16u;
        bool instanced = false;
        uint32_t instance_count = 1u;
        bool enable_collision = true;

        hgl::curve::CurveData curve;
        hgl::curve::CurveFrameOptions frame_options{};
        hgl::curve::SplineDeformParams deform_params{};
        hgl::curve::CurvePath baked_path{};

        uint64_t curve_revision = 0u;
        uint64_t collision_revision = 0u;

        hgl::curve::SplineForwardAxis GetSourceForwardAxis(const SplineMeshSourceDesc &desc) const
        {
            switch(desc.shape)
            {
                case SplineSourceShape::Tube:
                    return hgl::curve::SplineForwardAxis::Z;
                case SplineSourceShape::Ribbon2D:
                case SplineSourceShape::Plane:
                case SplineSourceShape::Cube:
                default:
                    return hgl::curve::SplineForwardAxis::Y;
            }
        }
    };
}
