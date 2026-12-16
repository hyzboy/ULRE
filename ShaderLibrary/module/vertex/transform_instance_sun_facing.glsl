// @ulre begin
// @ulre name transform_instance_sun_facing
// @ulre kind Transform
// @ulre priority 0
// @ulre uses scene_ubo
// @ulre uses instance_transform_helpers
// @ulre end
// Shadow-only vertical-axis card. Local +Y faces the horizontal direction of
// the main light, local +Z stays world up. This module never reads any camera.

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/vertex/helpers/instance_transform_helpers.glsl"

InstanceTransformData InstanceLoadTransform()
{
    return InstanceTransformBufferRef(draw_params.addr_instance_transforms).instances[gl_InstanceIndex];
}

mat3 InstanceCurrentSunFacingBasis()
{
    vec3 to_light = main_light.direction_intensity.xyz;
    float light_len2 = dot(to_light, to_light);
    vec3 L = (light_len2 > 1.0e-12 && light_len2 < 1.0e30)
           ? to_light * inversesqrt(light_len2)
           : vec3(0.0, 0.0, 1.0);

    const vec3 up = vec3(0.0, 0.0, 1.0);
    vec3 horizontal = L - up * dot(L, up);
    float horizontal_len2 = dot(horizontal, horizontal);
    // Near-zenith sunlight has no preferred azimuth. A fixed horizontal
    // normal still yields the correct edge-on (thin/empty) vertical card.
    horizontal = (horizontal_len2 > 1.0e-12)
               ? horizontal * inversesqrt(horizontal_len2)
               : vec3(0.0, 1.0, 0.0);
    vec3 right = normalize(cross(horizontal, up));
    return mat3(right, horizontal, up);
}

vec3 GetWorldPos(vec4 local_pos)
{
    InstanceTransformData inst = InstanceLoadTransform();
    mat3 basis = InstanceCurrentSunFacingBasis();
    vec3 scaled = local_pos.xyz * InstanceScale(inst);
    return InstancePosition(inst) + basis * scaled;
}

vec3 GetPrevWorldPos(vec4 local_pos)
{
    return GetWorldPos(local_pos);
}

vec3 GetWorldNormal(vec3 local_normal)
{
    return InstanceCurrentSunFacingBasis() * local_normal;
}

vec4 GetClipPos(vec4 local_pos)
{
    return camera.vp * vec4(GetWorldPos(local_pos), 1.000);
}
