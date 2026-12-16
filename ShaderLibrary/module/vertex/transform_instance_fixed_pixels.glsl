// @ulre begin
// @ulre name transform_instance_fixed_pixels
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre require Resource Viewport
// @ulre uses scene_ubo
// @ulre uses instance_transform_helpers
// @ulre end
// Stage 3: generic batch instance fixed-pixel size (World orientation only).
// Independent size strategy: instance.rotation/world scale are preserved for
// orientation; pixel_size and the geometry reference extent determine screen
// width/height in pixels. Does not enable camera facing.

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/vertex/helpers/instance_transform_helpers.glsl"

InstanceTransformData InstanceLoadTransform()
{
    return InstanceTransformBufferRef(draw_params.addr_instance_transforms).instances[gl_InstanceIndex];
}

mat3 InstanceCurrentFixedBasis(InstanceTransformData inst)
{
    return InstanceQuatToBasis(InstanceRotation(inst));
}

vec4 GetClipPos(vec4 local_pos)
{
    InstanceTransformData inst = InstanceLoadTransform();
    mat3 basis = InstanceCurrentFixedBasis(inst);
    vec2 reference_extent = vec2(draw_params.instance_reference_extent_x,
                                 draw_params.instance_reference_extent_y);
    return InstanceFixedPixelClipPos(local_pos, inst, basis, reference_extent,
                                     camera.vp, camera.projection,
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
    return normalize(InstanceCurrentFixedBasis(inst) * local_normal);
}
