// @ulre begin
// @ulre name transform_spline_instanced
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre uses spline_deform_helpers
// @ulre end
// Stage 3: resident curve deformation for instanced SplineMesh (new batch ABI).
#include "module/vertex/helpers/spline_deform_helpers.glsl"

vec3 GetWorldPos(vec4 local_pos)
{
    return SplineResidentWorldPosition(local_pos.xyz);
}

vec3 GetPrevWorldPos(vec4 local_pos)
{
    return GetWorldPos(local_pos);
}

vec3 GetWorldNormal(vec3 local_normal)
{
    return SplineResidentWorldNormal(Position, local_normal);
}

vec4 GetClipPos(vec4 local_pos)
{
    return camera.vp * vec4(GetWorldPos(local_pos), 1.0);
}
