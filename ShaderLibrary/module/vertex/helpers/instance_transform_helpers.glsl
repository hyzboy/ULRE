// @ulre begin
// @ulre name instance_transform_helpers
// @ulre kind Utility
// @ulre priority 0
// @ulre end
// Instance transform math shared by GPU-side batch material shaders.
// Mirrors inc/hgl/scene/render/InstanceTransformMath.h.
// AxisLocked final horizontal degeneracy threshold: h2 <= 1e-6 -> +Y.
// Functions take explicit camera/geometry inputs so they work with both 2D and
// 3D cameras and do not assume a particular material domain.

#include "module/descriptor/ssbo/instance_transform.glsl"

mat3 InstanceQuatToBasis(vec4 rotation)
{
    float len2 = dot(rotation, rotation);
    if (!(len2 > 1e-12))
        return mat3(1.0);

    vec4 q = rotation * inversesqrt(len2);
    float x = q.x, y = q.y, z = q.z, w = q.w;

    return mat3(
        vec3(1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y + w * z), 2.0 * (x * z - w * y)),
        vec3(2.0 * (x * y - w * z), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z + w * x)),
        vec3(2.0 * (x * z + w * y), 2.0 * (y * z - w * x), 1.0 - 2.0 * (x * x + y * y)));
}

// Returns a right-handed basis whose columns are [X, F, U], with +Y (F) facing
// the camera. U is camera up projected onto the plane perpendicular to F.
// Degenerate camera/up directions use right/world-axis fallbacks; never NaN.
mat3 InstanceFacingBasis(vec3 center, vec3 camera_pos, vec3 camera_up,
                         vec3 camera_right, vec3 fallback_forward,
                         vec3 camera_view_line, bool orthographic)
{
    vec3 F = orthographic ? -camera_view_line : (camera_pos - center);
    float f2 = dot(F, F);
    if (f2 > 1e-12)
        F *= inversesqrt(f2);
    else
    {
        f2 = dot(fallback_forward, fallback_forward);
        F = (f2 > 1e-12) ? fallback_forward * inversesqrt(f2) : vec3(0.0, 0.0, 1.0);
    }

    vec3 U = camera_up - F * dot(camera_up, F);
    float u2 = dot(U, U);
    if (!(u2 > 1e-12))
    {
        U = camera_right - F * dot(camera_right, F);
        u2 = dot(U, U);
    }
    if (!(u2 > 1e-12))
    {
        vec3 axis = (abs(F.z) < 0.9) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
        U = axis - F * dot(axis, F);
        u2 = dot(U, U);
    }
    U *= inversesqrt(u2);

    vec3 X = normalize(cross(F, U));
    return mat3(X, F, U);
}

mat3 InstanceScreenParallelBasis(vec3 camera_up, vec3 camera_right,
                                 vec3 camera_view_line, vec3 fallback_forward)
{
    vec3 F = -camera_view_line;
    float f2 = dot(F, F);
    if (!(f2 > 1e-12))
    {
        F = fallback_forward;
        f2 = dot(F, F);
    }
    F = (f2 > 1e-12) ? F * inversesqrt(f2) : vec3(0.0, 1.0, 0.0);

    vec3 U = camera_up - F * dot(camera_up, F);
    float u2 = dot(U, U);
    if (!(u2 > 1e-12))
    {
        U = camera_right - F * dot(camera_right, F);
        u2 = dot(U, U);
    }
    if (!(u2 > 1e-12))
    {
        vec3 axis = (abs(F.z) < 0.9) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
        U = axis - F * dot(axis, F);
        u2 = dot(U, U);
    }
    U = (u2 > 1e-12) ? U * inversesqrt(u2) : vec3(0.0, 0.0, 1.0);
    vec3 X = normalize(cross(F, U));
    return mat3(X, F, U);
}

mat3 InstanceAxisLockedBasis(vec3 center, vec3 camera_pos, vec3 camera_right,
                             vec3 fallback_forward, vec3 camera_view_line, bool orthographic)
{
    vec3 lock_up = vec3(0.0, 0.0, 1.0);
    vec3 F = orthographic ? -camera_view_line : (camera_pos - center);
    vec3 horizontal = F - lock_up * dot(F, lock_up);
    float h2 = dot(horizontal, horizontal);
    if (!(h2 > 1e-12))
    {
        horizontal = fallback_forward - lock_up * dot(fallback_forward, lock_up);
        h2 = dot(horizontal, horizontal);
    }
    if (!(h2 > 1e-12))
    {
        horizontal = camera_right - lock_up * dot(camera_right, lock_up);
        h2 = dot(horizontal, horizontal);
    }
    if (!(h2 > 1e-6))
        horizontal = vec3(0.0, 1.0, 0.0);
    else
        horizontal *= inversesqrt(h2);

    vec3 X = normalize(cross(horizontal, lock_up));
    return mat3(X, horizontal, lock_up);
}

mat3 InstanceVelocityBasis(InstanceTransformData inst, vec3 center, vec3 camera_pos,
                           vec3 camera_up, vec3 camera_right, vec3 fallback_forward,
                           vec3 camera_view_line, bool orthographic)
{
    vec3 F = vec3(inst.rotation[0], inst.rotation[1], inst.rotation[2]);
    float f2 = dot(F, F);
    if (!(f2 > 1e-12))
        return InstanceFacingBasis(center, camera_pos, camera_up, camera_right,
                                   fallback_forward, camera_view_line, orthographic);
    F *= inversesqrt(f2);

    vec3 U = camera_up - F * dot(camera_up, F);
    float u2 = dot(U, U);
    if (!(u2 > 1e-12))
    {
        U = camera_right - F * dot(camera_right, F);
        u2 = dot(U, U);
    }
    if (!(u2 > 1e-12))
    {
        vec3 axis = (abs(F.z) < 0.9) ? vec3(0.0, 0.0, 1.0) : vec3(1.0, 0.0, 0.0);
        U = axis - F * dot(axis, F);
        u2 = dot(U, U);
    }
    U = (u2 > 1e-12) ? U * inversesqrt(u2) : vec3(0.0, 0.0, 1.0);
    vec3 X = normalize(cross(F, U));
    return mat3(X, F, U);
}

// Impostor LOD crossfade alpha stored in free flags bits 22..30 (9 bits, 0 = 1.0).
float InstanceCrossfadeAlpha(uint flags)
{
    const uint quantized = (flags >> 22u) & 0x1FFu;
    return quantized == 0u ? 1.0 : float(quantized) / 511.0;
}

vec3 InstancePosition(InstanceTransformData inst)
{
    return vec3(inst.position[0], inst.position[1], inst.position[2]);
}

vec3 InstanceScale(InstanceTransformData inst)
{
    return vec3(inst.scale[0], inst.scale[1], inst.scale[2]);
}

vec4 InstanceRotation(InstanceTransformData inst)
{
    return vec4(inst.rotation[0], inst.rotation[1], inst.rotation[2], inst.rotation[3]);
}

// World/scale path. `basis` is either QuatToBasis(InstanceRotation(inst)) or InstanceFacingBasis.
vec4 InstanceWorldClipPos(vec4 local_pos, InstanceTransformData inst,
                          mat3 basis, mat4 view_projection)
{
    vec3 scaled = local_pos.xyz * InstanceScale(inst);
    vec3 center = InstancePosition(inst);
    return view_projection * vec4(center + basis * scaled, 1.0);
}

// Fixed pixel path for a geometry whose local reference half-extent is
// `reference_extent` (X/Y). Scale magnitude does not affect screen size; the sign
// of inst.scale.x mirrors local X (same convention as the World size path), so
// facing bases whose local +X lands on screen-left can use standard UVs.
// `basis` is the orientation-selected basis (World/FaceCamera/ScreenParallel/
// AxisLocked/VelocityAligned); the local X/Z reference box at center depth spans
// pixel_size pixels along those basis axes.
vec4 InstanceFixedPixelClipPos(vec4 local_pos, InstanceTransformData inst,
                               mat3 basis, vec2 reference_extent,
                               mat4 view_projection, mat4 projection,
                               vec2 viewport_resolution)
{
    vec3 center = InstancePosition(inst);
    vec4 center_clip = view_projection * vec4(center, 1.0);
    if (!(center_clip.w > 1e-6)
     || !(viewport_resolution.x > 0.0) || !(viewport_resolution.y > 0.0))
        return center_clip;

    float px = abs(projection[0][0]);
    float py = abs(projection[1][1]);
    if (!(px > 1e-6) || !(py > 1e-6))
        return center_clip;

    float world_x = (2.0 * center_clip.w) / (px * viewport_resolution.x);
    float world_y = (2.0 * center_clip.w) / (py * viewport_resolution.y);

    float sx = (inst.pixel_size[0] / (2.0 * reference_extent.x)) * world_x;
    float sy = (inst.pixel_size[1] / (2.0 * reference_extent.y)) * world_y;
    float mirror_x = (inst.scale[0] < 0.0) ? -1.0 : 1.0;

    vec3 scaled = vec3(local_pos.x * sx * mirror_x, local_pos.y * sy, local_pos.z * sy);
    return view_projection * vec4(center + basis * scaled, 1.0);
}
