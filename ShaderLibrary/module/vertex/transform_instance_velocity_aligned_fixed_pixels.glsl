// @ulre begin
// @ulre name transform_instance_velocity_aligned_fixed_pixels
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre require Resource Viewport
// @ulre uses scene_ubo
// @ulre uses instance_transform_helpers
// @ulre end
// Stage 3: VelocityAligned orientation combined with FixedPixelSize sizing.

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/vertex/helpers/instance_transform_helpers.glsl"

InstanceTransformData InstanceLoadTransform()
{
    return InstanceTransformBufferRef(draw_params.addr_instance_transforms).instances[gl_InstanceIndex];
}

mat3 InstanceCurrentVelocityBasis(InstanceTransformData inst)
{
    const bool orthographic = camera.projection[3][3] > 0.5;
    return InstanceVelocityBasis(inst, InstancePosition(inst), camera.pos,
                                 camera.camera_facing_up, camera.camera_facing_right,
                                 camera.view_line, camera.view_line, orthographic);
}

vec4 GetClipPos(vec4 local_pos)
{
    InstanceTransformData inst = InstanceLoadTransform();
    vec2 reference_extent = vec2(draw_params.instance_reference_extent_x,
                                 draw_params.instance_reference_extent_y);
    return InstanceFixedPixelClipPos(local_pos, inst, InstanceCurrentVelocityBasis(inst),
                                     reference_extent, camera.vp, camera.projection,
                                     vec2(viewport.viewport_resolution));
}

vec3 GetWorldPos(vec4 local_pos)
{
    vec4 clip = GetClipPos(local_pos);
    vec4 world = camera.inverse_vp * clip;
    return world.xyz / world.w;
}

vec3 GetPrevWorldPos(vec4 local_pos)
{
    return GetWorldPos(local_pos);
}

vec3 GetWorldNormal(vec3 local_normal)
{
    InstanceTransformData inst = InstanceLoadTransform();
    return normalize(InstanceCurrentVelocityBasis(inst) * local_normal);
}
