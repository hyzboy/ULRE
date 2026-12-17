// @ulre begin
// @ulre name transform_instance_screen_parallel
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre uses scene_ubo
// @ulre uses instance_transform_helpers
// @ulre end
// Stage 3: all instances share a camera-parallel screen basis (local +Y toward viewer).

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/vertex/helpers/instance_transform_helpers.glsl"

InstanceTransformData InstanceLoadTransform()
{
    return InstanceTransformBufferRef(draw_params.addr_instance_transforms).instances[gl_InstanceIndex];
}

mat3 InstanceCurrentScreenParallelBasis()
{
    return InstanceScreenParallelBasis(reference_camera.camera_facing_up,
                                       reference_camera.camera_facing_right,
                                       reference_camera.view_line, reference_camera.view_line);
}

vec3 GetWorldPos(vec4 local_pos)
{
    InstanceTransformData inst = InstanceLoadTransform();
    vec3 scaled = local_pos.xyz * InstanceScale(inst);
    return InstancePosition(inst) + InstanceCurrentScreenParallelBasis() * scaled;
}

vec3 GetPrevWorldPos(vec4 local_pos)
{
    return GetWorldPos(local_pos);
}

vec3 GetWorldNormal(vec3 local_normal)
{
    return normalize(InstanceCurrentScreenParallelBasis() * local_normal);
}

vec4 GetClipPos(vec4 local_pos)
{
    return camera.vp * vec4(GetWorldPos(local_pos), 1.0);
}
