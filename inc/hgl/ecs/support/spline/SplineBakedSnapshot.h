#pragma once

#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/curve/CurvePath.h>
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
