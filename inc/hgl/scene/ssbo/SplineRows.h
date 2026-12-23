#pragma once

#include <hgl/CoreType.h>

namespace hgl::scene::ssbo
{
    /// Device-shared description row. Row zero is reserved; section_offset is relative to the section pool base.
    struct alignas(16) SplineCurveRow
    {
        uint32_t section_offset = 0u;
        uint32_t section_count = 0u;
        uint32_t flags = 0u;
        uint32_t reserved = 0u;
    };

    /// Scalar layout shared by CPU baking and the Spline GPU deformation helpers.
    struct alignas(16) SplineSectionRow
    {
        float start_position[3];
        float end_position[3];
        float start_tangent[3];
        float end_tangent[3];
        float start_normal[3];
        float end_normal[3];
        float start_binormal[3];
        float end_binormal[3];
        float start_scale[3];
        float end_scale[3];
        float start_width;
        float end_width;
    };

    static_assert(sizeof(SplineCurveRow) == 16, "SplineCurveRow must be 16 bytes");
    static_assert(sizeof(SplineSectionRow) == 128, "SplineSectionRow must be 128 bytes");
}
