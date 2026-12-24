#pragma once

#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/type/ManagedArray.h>
#include <glm/glm.hpp>

namespace hgl::ecs
{
    struct SplineInstanceItem
    {
        hgl::curve::CurveData curve;
        glm::mat4 local_transform{1.0f};
    };

    struct InstancedSplineMeshComponent : public ComponentRow
    {
        hgl::PrimitiveHandle primitive_handle;
        AnsiString source_uri;

        hgl::ManagedArray<SplineInstanceItem> instances;

        SplineBakeMode bake_mode = SplineBakeMode::Curve3D;
        hgl::curve::SplineForwardAxis forward_axis = hgl::curve::SplineForwardAxis::Y;
        uint32_t section_count = 16u;
        hgl::curve::CurveFrameOptions frame_options{};
        hgl::math::Vector3f ribbon_up{0.0f, 0.0f, 1.0f};
        hgl::curve::CurveBakeOptions bake_options{};
        float range_start = 0.0f;
        float range_end = 1.0f;

        bool use_explicit_source_bounds = false;
        hgl::math::Vector3f source_bounds_min{-0.5f, -0.5f, -0.5f};
        hgl::math::Vector3f source_bounds_max{0.5f, 0.5f, 0.5f};

        bool enabled = true;
        bool enable_collision = true;
        float collision_width_scale = 1.0f;
        float collision_thickness_scale = 1.0f;

        uint64_t requested_revision = 1u;
        uint64_t cpu_revision = 0u;
        uint64_t published_revision = 0u;
        uint64_t collision_revision = 0u;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;

        uint32_t GetInstanceCount() const
        {
            return static_cast<uint32_t>(instances.GetCount());
        }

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

        void SetSourceBounds(const hgl::math::Vector3f &min_value, const hgl::math::Vector3f &max_value)
        {
            use_explicit_source_bounds = true;
            source_bounds_min = min_value;
            source_bounds_max = max_value;
            MarkDirty();
        }

        void ClearSourceBounds()
        {
            use_explicit_source_bounds = false;
            MarkDirty();
        }

        SplineInstanceItem *AddInstance(const hgl::curve::CurveData &curve)
        {
            return AddInstance(curve, glm::mat4(1.0f));
        }

        SplineInstanceItem *AddInstance(const hgl::curve::CurveData &curve,
                                        const glm::mat4 &local_transform)
        {
            SplineInstanceItem *item = instances.Create();
            if (item)
            {
                item->curve = curve;
                item->local_transform = local_transform;
                MarkDirty();
            }
            return item;
        }

        void ClearInstances()
        {
            instances.Clear();
            MarkDirty();
        }

        void OnDetach();
    };

    template<> struct ComponentTypeOf<InstancedSplineMeshComponent>
    {
        static constexpr ComponentType value = ComponentType::InstancedSplineMesh;
    };
}
