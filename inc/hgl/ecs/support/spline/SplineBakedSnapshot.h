#pragma once

#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineCurveCacheKey.h>
#include <hgl/curve/CurvePath.h>
#include <hgl/type/Smart.h>
#include <glm/gtc/matrix_transform.hpp>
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

    /// World-local immutable cache key: only curve shaping (canonical curve/path/sampling).
    /// Source mapping fields (axis, source range, source bounds, source mesh) never enter it.
    struct SplineLocalCacheKey
    {
        uint64_t hash = 0u;
        spline::SplineSectionKey section_key{};

        bool operator==(const SplineLocalCacheKey &other) const noexcept;
    };

    /// Immutable local-space curve result (never contains host transform or source mapping).
    struct SplineLocalCurveSnapshot
    {
        bool valid = false;
        bool drawable = false;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;
        uint64_t cpu_revision = 0u;
        uint64_t serial = 0u;
        uint32_t section_count = 0u;

        hgl::ValueArray<curve::SplineMeshSection> sections;
    };

    /// Mapping delta binding: applies source axis/range/bounds to an immutable local curve.
    struct SplineMappingBinding
    {
        bool valid = false;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;
        curve::SplineForwardAxis forward_axis = curve::SplineForwardAxis::Y;
        float range_start = 0.0f;
        float range_end = 1.0f;
        math::Vector3f source_bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f source_bounds_max{0.0f, 0.0f, 0.0f};
        curve::SplineDeformParams deform_params{};
        bool has_bounds = false;
        math::Vector3f bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f bounds_max{0.0f, 0.0f, 0.0f};
    };

    /// Bypass instance binding: immutable curve reference, independent local transform
    /// (identity by default) and source-mapping delta. It never copies CurveData.
    struct SplineInstanceBinding
    {
        bool valid = false;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;
        const SplineLocalCurveSnapshot *curve = nullptr;
        glm::mat4 local_transform{1.0f};
        SplineMappingBinding mapping{};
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

        hgl::ValueArray<SplineInstanceBinding> bindings;

        bool has_bounds = false;
        math::Vector3f bounds_min{0.0f, 0.0f, 0.0f};
        math::Vector3f bounds_max{0.0f, 0.0f, 0.0f};
    };

    /// Validate shaping-only fields and build the local curve cache key.
    SplineMeshStatusReason MakeSplineLocalCacheKey(const SplineMeshComponent &component,
                                                   SplineLocalCacheKey &out_key);

    /// Bake a local-space curve entry on cache miss. Host transforms and mapping are absent.
    SplineMeshStatusReason BakeSplineLocalSnapshot(const SplineMeshComponent &component,
                                                   uint64_t serial,
                                                   SplineLocalCurveSnapshot &out_snapshot);

    /// Bind source mapping fields to an immutable local curve and derive local bounds.
    SplineMeshStatusReason BuildSplineMappingBinding(const SplineLocalCurveSnapshot &curve,
                                                     SplineBakeMode mode,
                                                     curve::SplineForwardAxis forward_axis,
                                                     float range_start, float range_end,
                                                     const math::Vector3f &source_bounds_min,
                                                     const math::Vector3f &source_bounds_max,
                                                     SplineMappingBinding &out_binding);

    /// Validate an independent instance transform (finite translation/rotation/positive uniform scale;
    /// no mirror, shear, singular or non-uniform input).
    bool ValidateSplineInstanceTransform(const glm::mat4 &matrix,
                                         glm::mat3 *out_rotation = nullptr,
                                         float *out_scale = nullptr);

    /// Bind an immutable local curve reference and a source-mapping delta under an
    /// independent instance local transform. Identity transform is valid; mirror,
    /// shear, non-uniform, singular and non-affine matrices are rejected.
    SplineMeshStatusReason BuildSplineInstanceBinding(const SplineLocalCurveSnapshot *curve,
                                                      const SplineMappingBinding &mapping,
                                                      const glm::mat4 &local_transform,
                                                      SplineInstanceBinding &out_binding);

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
