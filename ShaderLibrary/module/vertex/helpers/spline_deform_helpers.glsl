// @ulre begin
// @ulre name spline_deform_helpers
// @ulre kind Utility
// @ulre priority 0
// @ulre uses scene_ubo
// @ulre end
// GPU spline mesh deformation helpers shared by single and instanced transform modules.
//
// Buffer layout is pointed to by draw_params.addr_instance_transforms:
//   offset 0:  SplineGPUHeader (32 bytes)
//   offset 32: SplineGPUSection array (128 bytes per section, scalar layout)
// When header.instance_stride_sections != 0, section base advances by
// gl_InstanceIndex * instance_stride_sections.
// This mirrors CMMath/hgl/curve/CurvePath.h SplineDeformParams and
// EvaluateSplineMeshVertex.

#include "module/descriptor/ubo/scene_ubo.glsl"

struct SplineGPUHeader
{
    uint forward_axis;
    uint section_count;
    uint instance_stride_sections;
    uint flags;
    float local_axis_min;
    float local_axis_max;
    float range_start;
    float range_end;
};

layout(buffer_reference, scalar, buffer_reference_align=16)
buffer SplineHeaderRef { SplineGPUHeader h; };

struct SplineGPUSection
{
    vec3 start_position;
    vec3 end_position;
    vec3 start_tangent;
    vec3 end_tangent;
    vec3 start_normal;
    vec3 end_normal;
    vec3 start_binormal;
    vec3 end_binormal;
    vec3 start_scale;
    vec3 end_scale;
    float start_width;
    float end_width;
};

layout(buffer_reference, scalar, buffer_reference_align=16)
buffer SplineSectionRef { SplineGPUSection s; };

const uint SPLINE_GPU_HEADER_BYTES = 32u;
const uint SPLINE_GPU_SECTION_BYTES = 128u;

struct SplineGPUFrame
{
    vec3 position;
    vec3 tangent;
    vec3 normal;
    vec3 binormal;
    vec3 scale;
    float width;
};

SplineGPUHeader SplineLoadHeader()
{
    return SplineHeaderRef(draw_params.addr_instance_transforms).h;
}

SplineGPUSection SplineLoadSection(SplineGPUHeader h, uint section_index, uint instance_index)
{
    uint base_section = 0u;
    if (h.instance_stride_sections != 0u)
        base_section = instance_index * h.instance_stride_sections;

    uint64_t addr = draw_params.addr_instance_transforms
        + uint64_t(SPLINE_GPU_HEADER_BYTES)
        + uint64_t(base_section + section_index) * uint64_t(SPLINE_GPU_SECTION_BYTES);
    return SplineSectionRef(addr).s;
}

float SplineAxisCoordinate(vec3 local_position, uint forward_axis)
{
    if (forward_axis == 0u)
        return local_position.x;
    if (forward_axis == 2u)
        return local_position.z;
    return local_position.y;
}

// Mirrors CMMath GetSplineDeformDistance: d = mix(range_start, range_end, t).
// Host validation guarantees finite values and 0 <= range_start < range_end <= 1.
float SplineDeformDistance(SplineGPUHeader h, float local_axis)
{
    float span = h.local_axis_max - h.local_axis_min;
    float t = (abs(span) > 1e-8) ? clamp((local_axis - h.local_axis_min) / span, 0.0, 1.0) : 0.0;
    float rs = clamp(h.range_start, 0.0, 1.0);
    float re = clamp(h.range_end, 0.0, 1.0);
    return mix(rs, re, t);
}

SplineGPUFrame SplineEvaluateFrame(SplineGPUHeader h, float local_axis, uint instance_index)
{
    SplineGPUFrame f;
    float d_norm = SplineDeformDistance(h, local_axis);

    uint count = max(h.section_count, 1u);
    float section_f = d_norm * float(count);
    uint index = uint(min(floor(section_f), float(count - 1u)));
    float u = clamp(section_f - float(index), 0.0, 1.0);

    SplineGPUSection s = SplineLoadSection(h, index, instance_index);
    f.position = mix(s.start_position, s.end_position, u);
    f.scale = mix(s.start_scale, s.end_scale, u);
    f.width = mix(s.start_width, s.end_width, u);

    vec3 raw_tangent = mix(s.start_tangent, s.end_tangent, u);
    float tangent_len = length(raw_tangent);
    if (tangent_len > 1e-8)
        f.tangent = raw_tangent / tangent_len;
    else
    {
        float fallback_len = length(s.start_tangent);
        f.tangent = (fallback_len > 1e-8) ? s.start_tangent / fallback_len : vec3(0.0, 0.0, 1.0);
    }

    vec3 raw_normal = mix(s.start_normal, s.end_normal, u);
    raw_normal -= f.tangent * dot(raw_normal, f.tangent);
    float normal_len = length(raw_normal);
    if (normal_len > 1e-8)
        f.normal = raw_normal / normal_len;
    else
    {
        vec3 fallback_normal = s.start_normal - f.tangent * dot(s.start_normal, f.tangent);
        float fallback_len = length(fallback_normal);
        f.normal = (fallback_len > 1e-8) ? fallback_normal / fallback_len : vec3(1.0, 0.0, 0.0);
    }

    vec3 raw_binormal = cross(f.normal, f.tangent);
    float binormal_len = length(raw_binormal);
    f.binormal = (binormal_len > 1e-8) ? raw_binormal / binormal_len : vec3(0.0, 1.0, 0.0);
    return f;
}

vec3 SplineDeformPosition(vec3 local_position, uint instance_index)
{
    SplineGPUHeader h = SplineLoadHeader();
    float local_axis = SplineAxisCoordinate(local_position, h.forward_axis);
    SplineGPUFrame f = SplineEvaluateFrame(h, local_axis, instance_index);

    float n_coord;
    float b_coord;
    float n_scale;
    float b_scale;
    // binormal = normal x tangent; X/Z forward negate the binormal coordinate so the
    // mapping stays a proper rotation (no mirrored normals / winding). Keep in sync with CurvePath.cpp.
    if (h.forward_axis == 0u)
    {
        n_coord = local_position.y;
        b_coord = -local_position.z;
        n_scale = f.scale.y;
        b_scale = f.scale.z;
    }
    else if (h.forward_axis == 2u)
    {
        n_coord = local_position.x;
        b_coord = -local_position.y;
        n_scale = f.scale.x;
        b_scale = f.scale.y;
    }
    else
    {
        n_coord = local_position.x;
        b_coord = local_position.z;
        n_scale = f.scale.x;
        b_scale = f.scale.z;
    }

    return f.position + f.normal * (n_coord * n_scale * f.width) + f.binormal * (b_coord * b_scale);
}

vec3 SplineDeformNormal(vec3 local_position, vec3 local_normal, uint instance_index)
{
    SplineGPUHeader h = SplineLoadHeader();
    float local_axis = SplineAxisCoordinate(local_position, h.forward_axis);
    SplineGPUFrame f = SplineEvaluateFrame(h, local_axis, instance_index);

    float n_forward;
    float n_normal;
    float n_binormal;
    float n_scale;
    float b_scale;
    if (h.forward_axis == 0u)
    {
        n_forward = local_normal.x;
        n_normal = local_normal.y;
        n_binormal = -local_normal.z;
        n_scale = f.scale.y;
        b_scale = f.scale.z;
    }
    else if (h.forward_axis == 2u)
    {
        n_forward = local_normal.z;
        n_normal = local_normal.x;
        n_binormal = -local_normal.y;
        n_scale = f.scale.x;
        b_scale = f.scale.y;
    }
    else
    {
        n_forward = local_normal.y;
        n_normal = local_normal.x;
        n_binormal = local_normal.z;
        n_scale = f.scale.x;
        b_scale = f.scale.z;
    }

    if (abs(n_scale) <= 1e-8)
        n_scale = 1.0;
    if (abs(b_scale) <= 1e-8)
        b_scale = 1.0;
    float n_scale_width = n_scale * f.width;
    if (abs(n_scale_width) <= 1e-8)
        n_scale_width = 1.0;

    vec3 world_normal = f.tangent * n_forward
        + f.normal * (n_normal / n_scale_width)
        + f.binormal * (n_binormal / b_scale);
    float len = length(world_normal);
    return (len > 1e-8) ? world_normal / len : f.normal;
}
