#pragma once

#include <hgl/ecs/core/entity/ComponentRow.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/curve/CurvePath.h>
#include <hgl/type/String.h>
#include <cstdint>

namespace hgl::ecs
{
    enum class SplineBakeMode : uint8_t
    {
        Curve3D = 0,
        Ribbon2D
    };

    enum class SplineMeshStatusReason : uint8_t
    {
        None = 0,
        WaitingResources,
        InvalidCurve,
        InvalidForwardAxis,
        UnsupportedTransform,
        InvalidSections,
        EmptyCurve,
        Disabled
    };

    struct SplineMeshComponent : public ComponentRow
    {
        hgl::PrimitiveHandle primitive_handle;
        AnsiString source_uri;

        hgl::curve::CurveData curve;
        SplineBakeMode bake_mode = SplineBakeMode::Curve3D;
        hgl::curve::SplineForwardAxis forward_axis = hgl::curve::SplineForwardAxis::Y;
        uint32_t section_count = 16u;
        hgl::curve::CurveFrameOptions frame_options{};
        hgl::math::Vector3f ribbon_up{0.0f, 0.0f, 1.0f};
        hgl::curve::CurveBakeOptions bake_options{};
        float range_start = 0.0f;
        float range_end = 1.0f;

        bool enabled = true;
        bool enable_collision = true;
        float collision_width_scale = 1.0f;
        float collision_thickness_scale = 1.0f;

        uint64_t requested_revision = 1u;
        uint64_t cpu_revision = 0u;
        uint64_t published_revision = 0u;
        uint64_t collision_revision = 0u;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;

        void MarkDirty()
        {
            ++requested_revision;
            status_reason = SplineMeshStatusReason::None;
        }

        void SetPrimitiveHandle(const hgl::PrimitiveHandle handle)
        {
            primitive_handle = handle;
            MarkDirty();
        }

        void SetCurve(const hgl::curve::CurveData &value)
        {
            curve = value;
            MarkDirty();
        }

        void OnDetach();
    };

    template<> struct ComponentTypeOf<SplineMeshComponent>
    {
        static constexpr ComponentType value = ComponentType::SplineMesh;
    };
}
