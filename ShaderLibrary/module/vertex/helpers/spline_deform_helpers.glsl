// @ulre begin
// @ulre name spline_deform_helpers
// @ulre kind Utility
// @ulre priority 0
// @ulre uses scene_ubo
// @ulre end
// GPU spline mesh deformation helpers shared by single and instanced transform modules.
//
// New batch ABI (sc-shader):
//   draw_params.addr_instance_transforms -> SplineBatchHeader (32 B) + instance rows (80 B)
//   global_addresses.addr_spline_curve_pool -> SplineCurveRow[] (16 B)
//   global_addresses.addr_spline_section_pool -> SplineSectionRow[] (128 B)
// Position order: host L2W * instance local_to_batch * local curve deformation.
// The L2W index table is addressed by absolute gl_InstanceIndex; the batch
// instance table is addressed by gl_InstanceIndex - draw_params.first_instance.

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "contract/spline_batch_contract.glsl"

struct SplineResidentFrame
{
    vec3 position;
    vec3 tangent;
    vec3 normal;
    vec3 binormal;
    vec3 scale;
    float width;
};

float SplineAxisCoordinate(vec3 local_position, uint forward_axis)
{
    if (forward_axis == 0u)
        return local_position.x;
    if (forward_axis == 2u)
        return local_position.z;
    return local_position.y;
}

float SplineDeformDistance(SplineBatchHeader h, float local_axis)
{
    float span = h.local_axis_max - h.local_axis_min;
    float t = (abs(span) > 1e-8) ? clamp((local_axis - h.local_axis_min) / span, 0.0, 1.0) : 0.0;
    float rs = clamp(h.range_start, 0.0, 1.0);
    float re = clamp(h.range_end, 0.0, 1.0);
    return mix(rs, re, t);
}

uint SplineLocalInstanceIndex()
{
    return SplineBatchInstanceIndex(uint(gl_InstanceIndex), draw_params.first_instance);
}

SplineBatchInstanceRow SplineLoadInstanceRow()
{
    uint64_t table_addr = draw_params.addr_instance_transforms
        + uint64_t(HGL_SPLINE_BATCH_INSTANCE_TABLE_OFFSET);
    return SplineBatchInstanceTableRef(table_addr).rows[SplineLocalInstanceIndex()];
}

SplineResidentFrame SplineEvaluateResidentFrame(SplineBatchHeader h,
                                                SplineCurveRow curve,
                                                float local_axis)
{
    SplineResidentFrame f;
    float d_norm = SplineDeformDistance(h, local_axis);
    uint count = max(curve.section_count, 1u);
    float section_f = d_norm * float(count);
    uint index = uint(min(floor(section_f), float(count - 1u)));
    float u = clamp(section_f - float(index), 0.0, 1.0);

    SplineSectionRow s = SplineSectionRowRef(global_addresses.addr_spline_section_pool)
        .rows[curve.section_offset + index];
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

vec3 SplineDeformResidentLocalPosition(vec3 local_position,
                                       SplineBatchHeader h,
                                       SplineCurveRow curve)
{
    float local_axis = SplineAxisCoordinate(local_position, h.forward_axis);
    SplineResidentFrame f = SplineEvaluateResidentFrame(h, curve, local_axis);

    float n_coord;
    float b_coord;
    float n_scale;
    float b_scale;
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

vec3 SplineDeformResidentLocalNormal(vec3 local_position,
                                     vec3 local_normal,
                                     SplineBatchHeader h,
                                     SplineCurveRow curve)
{
    float local_axis = SplineAxisCoordinate(local_position, h.forward_axis);
    SplineResidentFrame f = SplineEvaluateResidentFrame(h, curve, local_axis);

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

    vec3 local_out = f.tangent * n_forward
        + f.normal * (n_normal / n_scale_width)
        + f.binormal * (n_binormal / b_scale);
    float len = length(local_out);
    return (len > 1e-8) ? local_out / len : f.normal;
}

mat4 SplineResidentCombinedMatrix()
{
    uint transform_id = ResolveTransformID(uint(gl_InstanceIndex));
    SplineBatchInstanceRow row = SplineLoadInstanceRow();
    return l2w.mats[transform_id] * row.local_to_batch;
}

vec3 SplineResidentWorldPosition(vec3 local_position)
{
    SplineBatchHeader h = SplineBatchHeaderRef(draw_params.addr_instance_transforms).h;
    uint curve_row = SplineLoadInstanceRow().curve_row;
    SplineCurveRow curve = SplineCurveRowRef(global_addresses.addr_spline_curve_pool).rows[curve_row];
    vec3 local_deformed = SplineDeformResidentLocalPosition(local_position, h, curve);
    mat4 combined = SplineResidentCombinedMatrix();
    return (combined * vec4(local_deformed, 1.0)).xyz;
}

vec3 SplineResidentWorldNormal(vec3 local_position, vec3 local_normal)
{
    SplineBatchHeader h = SplineBatchHeaderRef(draw_params.addr_instance_transforms).h;
    uint curve_row = SplineLoadInstanceRow().curve_row;
    SplineCurveRow curve = SplineCurveRowRef(global_addresses.addr_spline_curve_pool).rows[curve_row];
    vec3 local_deformed = SplineDeformResidentLocalNormal(local_position, local_normal, h, curve);
    mat4 combined = SplineResidentCombinedMatrix();
    // Host and instance transforms are validated rigid + positive uniform scale;
    // normalize(mat3(combined) * n) equals normalize(inverse-transpose(combined) * n).
    vec3 world_normal = mat3(combined) * local_deformed;
    float len = length(world_normal);
    return (len > 1e-8) ? world_normal / len : local_deformed;
}
