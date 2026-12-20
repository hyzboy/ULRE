// @ulre begin
// @ulre name impostor_reconstruction
// @ulre kind Utility
// @ulre priority 0
// @ulre uses instance_transform_helpers
// @ulre uses instance_impostor_binding
// @ulre uses bindless_textures
// @ulre sampler_reference Nearest
// @ulre sampler_reference Linear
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
    uint64_t view_meta_addr;
};

struct ImpostorBlendSample
{
    uint layer;
    vec2 uv;
    float weight;
    float coverage;
    float linear_depth;
    bool valid;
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
    ctx.view_meta_addr = binding.view_meta_addr;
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

ImpostorViewMeta ImpostorLoadViewMeta(ImpostorReconstructionContext ctx, uint layer)
{
    ImpostorViewMeta meta;
    ImpostorViewMetaRef meta_ref = ImpostorViewMetaRef(ctx.view_meta_addr);
    meta.right = meta_ref.views[layer].right;
    meta.up = meta_ref.views[layer].up;
    meta.direction = meta_ref.views[layer].direction;
    meta.center_half = meta_ref.views[layer].center_half;
    meta.depth_range = meta_ref.views[layer].depth_range;
    return meta;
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

mat3 ImpostorModelRotation(ImpostorReconstructionContext ctx)
{
    const mat3 q = InstanceQuatToBasis(InstanceRotation(ctx.inst));
    // q = R_model * [-right, direction, up]; transpose(Mq) = inverse(Mq).
    const mat3 mq = mat3(-ctx.meta.right.xyz, ctx.meta.direction.xyz, ctx.meta.up.xyz);
    return q * transpose(mq);
}

vec3 ImpostorLocalPlanePoint(ImpostorViewMeta meta, vec2 uv)
{
    const float half_extent = max(meta.center_half.w, 1e-6);
    return meta.center_half.xyz
         + meta.right.xyz * ((uv.x * 2.0 - 1.0) * half_extent)
         + meta.up.xyz * ((1.0 - 2.0 * uv.y) * half_extent);
}

bool ImpostorDecodeViewDepth(ImpostorReconstructionContext ctx,
                             ImpostorViewMeta meta,
                             uint layer,
                             vec2 uv,
                             out float linear_depth)
{
    linear_depth = 0.0;
    if (!ImpostorHasDepth(ctx))
        return true;
    const vec4 depth_sample = Sample2DArray(ctx.depth_handle, NearestSampler, uv, float(layer));
    if (meta.depth_range.z > 0.5 && depth_sample.g < 0.5)
        return false;
    linear_depth = meta.depth_range.x + depth_sample.r * (meta.depth_range.y - meta.depth_range.x);
    return true;
}

float ImpostorBlendWeight(ImpostorReconstructionContext ctx, uint slot)
{
    if (!ImpostorHasDepth(ctx))
        return slot == 0u ? 1.0 : 0.0;
    if ((ctx.inst.flags & 0x80000000u) == 0u)
        return slot == 0u ? 1.0 : 0.0;
    const float w1 = clamp(ctx.inst.pixel_size[0], 0.0, 1.0);
    const float w2 = clamp(ctx.inst.pixel_size[1], 0.0, 1.0 - w1);
    if (slot == 0u)
        return 1.0 - w1 - w2;
    if (slot == 1u)
        return w1;
    return slot == 2u ? w2 : 0.0;
}

uint ImpostorBlendLayer(ImpostorReconstructionContext ctx, uint slot)
{
    if (slot == 0u || (ctx.inst.flags & 0x80000000u) == 0u)
        return ctx.layer;
    if (slot == 1u)
        return ctx.inst.flags & 0x7FFu;
    return (ctx.inst.flags >> 11u) & 0x7FFu;
}

vec3 ImpostorPrimaryLocalSurface(ImpostorReconstructionContext ctx, vec2 uv)
{
    const vec3 plane = ImpostorLocalPlanePoint(ctx.meta, uv);
    float linear_depth = 0.0;
    if (!ImpostorDecodeViewDepth(ctx, ctx.meta, ctx.layer, uv, linear_depth))
        return plane;
    return plane - ctx.meta.direction.xyz * linear_depth;
}

// Reproject the primary view's proxy surface point into the neighbour view's
// orthographic capture plane. Neighbour views may have different framing and
// basis; assuming the same UV would smear unrelated texels and depth ranges.
ImpostorBlendSample ImpostorLoadBlendSample(ImpostorReconstructionContext ctx, vec2 primary_uv, uint slot)
{
    ImpostorBlendSample smp;
    smp.layer = ImpostorBlendLayer(ctx, slot);
    smp.uv = primary_uv;
    smp.weight = ImpostorBlendWeight(ctx, slot);
    smp.coverage = 0.0;
    smp.linear_depth = 0.0;
    smp.valid = false;
    if (smp.weight <= 0.0 || smp.layer >= 2048u)
        return smp;

    ImpostorViewMeta meta = ctx.meta;
    if (smp.layer != ctx.layer)
        meta = ImpostorLoadViewMeta(ctx, smp.layer);

    if (smp.layer != ctx.layer)
    {
        const vec3 seed = ImpostorPrimaryLocalSurface(ctx, primary_uv);
        const float half_extent = max(meta.center_half.w, 1e-6);
        const vec3 rel = seed - meta.center_half.xyz;
        smp.uv = vec2(0.5 + dot(rel, meta.right.xyz) / (2.0 * half_extent),
                         0.5 - dot(rel, meta.up.xyz) / (2.0 * half_extent));
        if (any(isnan(smp.uv)) || any(isinf(smp.uv))
         || smp.uv.x < -1.0e-4 || smp.uv.x > 1.0 + 1.0e-4
         || smp.uv.y < -1.0e-4 || smp.uv.y > 1.0 + 1.0e-4)
            return smp;
        smp.uv = clamp(smp.uv, vec2(0.0), vec2(1.0));
    }

    const vec4 base = Sample2DArray(ctx.base_color_handle, NearestSampler, smp.uv, float(smp.layer));
    if (!ImpostorDecodeViewDepth(ctx, meta, smp.layer, smp.uv, smp.linear_depth))
        return smp;
    smp.coverage = clamp(base.a, 0.0, 1.0);
    smp.valid = smp.coverage > 1.0e-4;
    return smp;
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
    const vec4 normal_sample = Sample2DArray(ctx.normal_handle, LinearSampler,
                                             uv, float(ctx.layer));
    const vec3 local_normal = normal_sample.xyz * 2.0 - 1.0;
    const mat3 model_rotation = ImpostorModelRotation(ctx);
    return normalize(model_rotation * local_normal);
}

// Blend the per-view reconstructed local surface positions and model-local
// normals, then transform once with the instance model rotation/scale. Each
// view uses its own reprojected UV, depth and framing; views whose smp is
// outside the capture frame or lacks coverage contribute no geometry.
void ImpostorReconstructBlendedSurface(ImpostorReconstructionContext ctx,
                                       vec2 primary_uv,
                                       out vec3 world_pos,
                                       out vec3 world_normal)
{
    vec3 local_pos_sum = vec3(0.0);
    vec3 local_normal_sum = vec3(0.0);
    float weight_sum = 0.0;
    for (uint slot = 0u; slot < 3u; ++slot)
    {
        const ImpostorBlendSample smp = ImpostorLoadBlendSample(ctx, primary_uv, slot);
        if (!smp.valid)
            continue;
        ImpostorViewMeta meta = ctx.meta;
        if (smp.layer != ctx.layer)
            meta = ImpostorLoadViewMeta(ctx, smp.layer);
        const vec3 local_pos = ImpostorLocalPlanePoint(meta, smp.uv)
                             - meta.direction.xyz * smp.linear_depth;
        const vec4 normal_sample = Sample2DArray(ctx.normal_handle, LinearSampler,
                                                 smp.uv, float(smp.layer));
        const vec3 local_normal = normal_sample.xyz * 2.0 - 1.0;
        const float effective_weight = smp.weight * smp.coverage;
        local_pos_sum += local_pos * effective_weight;
        local_normal_sum += local_normal * effective_weight;
        weight_sum += effective_weight;
    }

    const mat3 model_rotation = ImpostorModelRotation(ctx);
    if (weight_sum <= 1.0e-6)
    {
        // Fully transparent smp will be discarded by alpha test; keep a finite
        // proxy surface so depth/ddx/ddy never see NaN or zero tangents.
        const ImpostorViewMeta meta = ctx.meta;
        float linear_depth = 0.0;
        ImpostorDecodeViewDepth(ctx, meta, ctx.layer, primary_uv, linear_depth);
        const vec3 local_pos = ImpostorLocalPlanePoint(meta, primary_uv)
                             - meta.direction.xyz * linear_depth;
        const vec4 normal_sample = Sample2DArray(ctx.normal_handle, LinearSampler,
                                                 primary_uv, float(ctx.layer));
        world_pos = InstancePosition(ctx.inst)
                  + model_rotation * ((local_pos - ctx.meta.center_half.xyz) * ImpostorModelScale(ctx));
        world_normal = normalize(model_rotation * (normal_sample.xyz * 2.0 - 1.0));
        return;
    }

    const vec3 blended_local_pos = local_pos_sum / weight_sum;
    const vec3 blended_local_normal = local_normal_sum / weight_sum;
    world_pos = InstancePosition(ctx.inst)
              + model_rotation * ((blended_local_pos - ctx.meta.center_half.xyz) * ImpostorModelScale(ctx));
    world_normal = normalize(model_rotation * blended_local_normal);
}

#endif // HGL_IMPOSTOR_RECONSTRUCTION_GLSL
