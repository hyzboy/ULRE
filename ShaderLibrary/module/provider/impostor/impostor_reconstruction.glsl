// @ulre begin
// @ulre name impostor_reconstruction
// @ulre kind Utility
// @ulre priority 0
// @ulre uses instance_transform_helpers
// @ulre uses instance_impostor_binding
// @ulre uses bindless_textures
// @ulre end
// Impostor local surface reconstruction shared by the PBR material source and
// NTB provider. World positions are reconstructed by removing the encoded
// view-space depth along the saved capture direction; normals are decoded in
// model-local space and transformed by the instance's model rotation.
#ifndef HGL_IMPOSTOR_RECONSTRUCTION_GLSL
#define HGL_IMPOSTOR_RECONSTRUCTION_GLSL

#include "contract/sampler_presets.glsl"
#include "module/descriptor/bindless_textures.glsl"
#include "module/descriptor/ssbo/instance_impostor_binding.glsl"
#include "module/vertex/helpers/instance_transform_helpers.glsl"

struct ImpostorReconstructionContext
{
    InstanceTransformData inst;
    ImpostorViewMeta meta;
    uint layer;
    uint base_color_handle;
    uint normal_handle;
    uint material_handle;
    uint emissive_handle;
    uint depth_handle;
};

ImpostorReconstructionContext LoadImpostorReconstructionContext(uint data_index)
{
    ImpostorReconstructionContext ctx;
    InstanceImpostorBindingRef binding = InstanceImpostorBindingRef(pc_root.addr_texture_references);
    ctx.base_color_handle = binding.base_color_handle;
    ctx.normal_handle = binding.normal_handle;
    ctx.material_handle = binding.material_handle;
    ctx.emissive_handle = binding.emissive_handle;
    ctx.depth_handle = binding.depth_handle;
    ctx.inst = InstanceTransformBufferRef(binding.instance_transforms).instances[data_index];
    ctx.layer = ctx.inst.texture_layer;
    ImpostorViewMetaRef meta_ref = ImpostorViewMetaRef(binding.view_meta_addr);
    ctx.meta.right = meta_ref.views[ctx.layer].right;
    ctx.meta.up = meta_ref.views[ctx.layer].up;
    ctx.meta.direction = meta_ref.views[ctx.layer].direction;
    ctx.meta.center_half = meta_ref.views[ctx.layer].center_half;
    ctx.meta.depth_range = meta_ref.views[ctx.layer].depth_range;
    return ctx;
}

bool ImpostorHasDepth(ImpostorReconstructionContext ctx)
{
    return ctx.depth_handle != 0u;
}

float ImpostorModelScale(ImpostorReconstructionContext ctx)
{
    const float local_half_extent = max(ctx.meta.center_half.w, 1.0e-6);
    return abs(ctx.inst.scale[2]) / local_half_extent;
}

vec3 ImpostorViewDirectionWorld(ImpostorReconstructionContext ctx)
{
    const mat3 q = InstanceQuatToBasis(InstanceRotation(ctx.inst));
    return q[1];
}

vec3 ImpostorReconstructWorldPosition(ImpostorReconstructionContext ctx,
                                      vec3 plane_world_pos,
                                      vec2 uv,
                                      out float linear_depth)
{
    linear_depth = 0.0;
    if (!ImpostorHasDepth(ctx))
        return plane_world_pos;

    const vec4 depth_sample = Sample2DArray(ctx.depth_handle, NearestSampler,
                                            uv, float(ctx.layer));
    const bool depth_has_coverage = ctx.meta.depth_range.z > 0.5;
    if (depth_has_coverage && depth_sample.g < 0.5)
        return plane_world_pos;

    const float depth_min = ctx.meta.depth_range.x;
    const float depth_max = ctx.meta.depth_range.y;
    linear_depth = depth_min + depth_sample.r * (depth_max - depth_min);
    return plane_world_pos - ImpostorViewDirectionWorld(ctx)
         * (linear_depth * ImpostorModelScale(ctx));
}

vec3 ImpostorReconstructWorldNormal(ImpostorReconstructionContext ctx, vec2 uv)
{
    const vec4 normal_sample = Sample2DArray(ctx.normal_handle, NearestSampler,
                                             uv, float(ctx.layer));
    const vec3 local_normal = normal_sample.xyz * 2.0 - 1.0;
    const mat3 q = InstanceQuatToBasis(InstanceRotation(ctx.inst));
    // q = R_model * [-right, direction, up]; transpose(Mq) = inverse(Mq).
    const mat3 mq = mat3(-ctx.meta.right.xyz, ctx.meta.direction.xyz, ctx.meta.up.xyz);
    const mat3 model_rotation = q * transpose(mq);
    return normalize(model_rotation * local_normal);
}

#endif // HGL_IMPOSTOR_RECONSTRUCTION_GLSL
