// @ulre begin
// @ulre name transform_spline_mesh
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre uses spline_deform_helpers
// @ulre end
// Stage 3: real-time SplineMesh deformation.
// Reads the spline header/section table from draw_params.addr_instance_transforms
// and deforms the source mesh using section 0 (single SplineMesh path).

#include "module/vertex/helpers/spline_deform_helpers.glsl"

vec3 GetWorldPos(vec4 local_pos)
{
    return SplineDeformPosition(local_pos.xyz, 0u);
}

vec3 GetPrevWorldPos(vec4 local_pos)
{
    return GetWorldPos(local_pos);
}

vec3 GetWorldNormal(vec3 local_normal)
{
    return SplineDeformNormal(Position, local_normal, 0u);
}

vec4 GetClipPos(vec4 local_pos)
{
    return camera.vp * vec4(GetWorldPos(local_pos), 1.0);
}
