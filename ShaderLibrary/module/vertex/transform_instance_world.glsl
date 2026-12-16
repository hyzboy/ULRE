// @ulre begin
// @ulre name transform_instance_world
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre uses scene_ubo
// @ulre uses instance_transform_helpers
// @ulre end
// Stage 3: generic batch instance world TRS.
// Reads per-instance position/quaternion/scale from the instance record and
// projects through the active camera. No CPU 4x4 world matrix is used.

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/vertex/helpers/instance_transform_helpers.glsl"

InstanceTransformData InstanceLoadTransform()
{
    return InstanceTransformBufferRef(draw_params.addr_instance_transforms).instances[gl_InstanceIndex];
}

mat3 InstanceCurrentWorldBasis(InstanceTransformData inst)
{
    return InstanceQuatToBasis(InstanceRotation(inst));
}

vec3 GetWorldPos(vec4 local_pos)
{
    InstanceTransformData inst = InstanceLoadTransform();
    mat3 basis = InstanceCurrentWorldBasis(inst);
    vec3 scaled = local_pos.xyz * InstanceScale(inst);
    return InstancePosition(inst) + basis * scaled;
}

vec3 GetPrevWorldPos(vec4 local_pos)
{
    return GetWorldPos(local_pos);
}

vec3 GetWorldNormal(vec3 local_normal)
{
    InstanceTransformData inst = InstanceLoadTransform();
    return normalize(InstanceCurrentWorldBasis(inst) * local_normal);
}

vec4 GetClipPos(vec4 local_pos)
{
    return camera.vp * vec4(GetWorldPos(local_pos), 1.0);
}
