// @ulre begin
// @ulre name transform_instance_camera_facing
// @ulre kind Transform
// @ulre priority 0
// @ulre require Resource Camera
// @ulre uses scene_ubo
// @ulre uses instance_transform_helpers
// @ulre end
// Stage 3: batch instance whole-model camera facing (local +Y front).
// Independent orientation strategy: keeps instance world scale and geometry shape.
// Does not enable fixed-pixel sizing.

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/vertex/helpers/instance_transform_helpers.glsl"

InstanceTransformData InstanceLoadTransform()
{
    return InstanceTransformBufferRef(draw_params.addr_instance_transforms).instances[gl_InstanceIndex];
}

mat3 InstanceCurrentFacingBasis(InstanceTransformData inst)
{
    // Orientation uses the observation reference camera. In color passes this
    // is the active camera; in shadow passes it is the explicit reference view.
    const bool orthographic = reference_camera.projection[3][3] > 0.5;
    return InstanceFacingBasis(InstancePosition(inst),
                               reference_camera.pos,
                               reference_camera.camera_facing_up,
                               reference_camera.camera_facing_right,
                               reference_camera.view_line,
                               reference_camera.view_line,
                               orthographic);
}

vec3 GetWorldPos(vec4 local_pos)
{
    InstanceTransformData inst = InstanceLoadTransform();
    mat3 basis = InstanceCurrentFacingBasis(inst);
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
    mat3 basis = InstanceCurrentFacingBasis(inst);
    return normalize(basis * local_normal);
}

vec4 GetClipPos(vec4 local_pos)
{
    InstanceTransformData inst = InstanceLoadTransform();
    mat3 basis = InstanceCurrentFacingBasis(inst);
    return camera.vp * vec4(GetWorldPos(local_pos), 1.0);
}
