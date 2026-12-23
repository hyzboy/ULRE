#pragma once

#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineCurveCacheKey.h>
#include <hgl/curve/CurvePath.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>
#include <glm/glm.hpp>
#include <cstdint>

namespace hgl::ecs
{
    struct SplineBakedSnapshot
    {
        bool valid = false;
        bool drawable = false;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;

        uint64_t cpu_revision = 0u;
        uint64_t serial = 0u;

        uint32_t section_count = 0u;
        uint32_t instance_count = 0u;
        hgl::curve::SplineDeformParams deform_params{};

        hgl::ValueArray<hgl::curve::SplineMeshSection> sections;
        hgl::ValueArray<hgl::curve::SplineMeshSection> local_sections;

        bool has_source_bounds = false;
        hgl::math::Vector3f source_bounds_min{0.0f, 0.0f, 0.0f};
        hgl::math::Vector3f source_bounds_max{0.0f, 0.0f, 0.0f};

        bool has_bounds = false;
        hgl::math::Vector3f bounds_min{0.0f, 0.0f, 0.0f};
        hgl::math::Vector3f bounds_max{0.0f, 0.0f, 0.0f};
    };

    /// World-local immutable cache key: section shaping (canonical curve/path/sampling)
    /// plus the fields that determine source-axis mapping and conservative local bounds.
    struct SplineLocalCacheKey
    {
        uint64_t hash = 0u;
        spline::SplineSectionKey section_key{};
        curve::SplineForwardAxis forward_axis = curve::SplineForwardAxis::Y;
        float range_start = 0.0f;
        float range_end = 1.0f;
        math::Vector3f source_bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f source_bounds_max{0.0f, 0.0f, 0.0f};

        bool operator==(const SplineLocalCacheKey &other) const noexcept;
    };

    /// Immutable local-space curve result (never contains host world transform).
    struct SplineLocalCurveSnapshot
    {
        bool valid = false;
        bool drawable = false;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;
        uint64_t cpu_revision = 0u;
        uint64_t serial = 0u;
        uint32_t section_count = 0u;

        curve::SplineDeformParams deform_params{};
        hgl::ValueArray<curve::SplineMeshSection> sections;

        bool has_source_bounds = false;
        math::Vector3f source_bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f source_bounds_max{0.0f, 0.0f, 0.0f};
        bool has_bounds = false;
        math::Vector3f bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f bounds_max{0.0f, 0.0f, 0.0f};
    };

    /// Per-entity immutable local view referencing shared curve cache entries.
    struct SplineLocalCacheSnapshot
    {
        bool valid = false;
        bool drawable = false;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;
        uint64_t cpu_revision = 0u;
        uint64_t serial = 0u;
        uint32_t section_count = 0u;
        uint32_t instance_count = 0u;
        curve::SplineDeformParams deform_params{};
        bool has_source_bounds = false;
        math::Vector3f source_bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f source_bounds_max{0.0f, 0.0f, 0.0f};

        const SplineLocalCurveSnapshot *single_curve = nullptr;
        hgl::ValueArray<const SplineLocalCurveSnapshot *> instance_curves;

        bool has_bounds = false;
        math::Vector3f bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f bounds_max{0.0f, 0.0f, 0.0f};
    };

    /// Build the cache key from validated component inputs; no world transform participates.
    SplineMeshStatusReason MakeSplineLocalCacheKey(const SplineMeshComponent &component,
                                                   const hgl::math::Vector3f &source_bounds_min,
                                                   const hgl::math::Vector3f &source_bounds_max,
                                                   SplineLocalCacheKey &out_key);

    /// Bake a local-space curve entry on cache miss. Host transforms are intentionally absent.
    SplineMeshStatusReason BakeSplineLocalSnapshot(const SplineMeshComponent &component,
                                                   const hgl::math::Vector3f &source_bounds_min,
                                                   const hgl::math::Vector3f &source_bounds_max,
                                                   uint64_t serial,
                                                   SplineLocalCurveSnapshot &out_snapshot);

    SplineMeshStatusReason BakeSplineSnapshot(const SplineMeshComponent &component,
                                               const glm::mat4 &world_transform,
                                               const hgl::math::Vector3f &source_bounds_min,
                                               const hgl::math::Vector3f &source_bounds_max,
                                               const uint64_t serial,
                                               SplineBakedSnapshot &out_snapshot);

    SplineMeshStatusReason BakeSplineSnapshot(const InstancedSplineMeshComponent &component,
                                               const glm::mat4 &world_transform,
                                               const hgl::math::Vector3f &source_bounds_min,
                                               const hgl::math::Vector3f &source_bounds_max,
                                               const uint64_t serial,
                                               SplineBakedSnapshot &out_snapshot);
}
