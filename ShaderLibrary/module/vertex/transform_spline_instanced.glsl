// @ulre begin
// @ulre name transform_spline_instanced
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre uses spline_deform_helpers
// @ulre end
// Stage 3: instanced SplineMesh deformation.
// Each instance selects its own contiguous section slice in the shared BDA table
// via header.instance_stride_sections and gl_InstanceIndex.

#include "module/vertex/helpers/spline_deform_helpers.glsl"

vec3 GetWorldPos(vec4 local_pos)
{
    return SplineDeformPosition(local_pos.xyz, uint(gl_InstanceIndex));
}

vec3 GetPrevWorldPos(vec4 local_pos)
{
    return GetWorldPos(local_pos);
}

vec3 GetWorldNormal(vec3 local_normal)
{
    return SplineDeformNormal(Position, local_normal, uint(gl_InstanceIndex));
}

vec4 GetClipPos(vec4 local_pos)
{
    return camera.vp * vec4(GetWorldPos(local_pos), 1.0);
}
