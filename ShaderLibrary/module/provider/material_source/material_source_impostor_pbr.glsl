// @ulre begin
// @ulre name material_source_impostor_pbr
// @ulre kind Utility
// @ulre priority 0
// @ulre slot material_source_provider
// @ulre require ProducedSemantic UV0
// @ulre sampler_reference Nearest
// @ulre uses material_source_interface
// @ulre uses bindless_textures
// @ulre uses instance_impostor_binding
// @ulre uses impostor_reconstruction
// @ulre end
// PBR surface source for captured Impostor channels.
// BaseColor: linear RGB + coverage A; Material: R=roughness,G=metallic,B=AO;
// Emissive: RGB + fresnel A. Sampling is nearest texel to keep coverage and
// decoded depth consistent at silhouette boundaries.
#ifndef HGL_MATERIAL_SOURCE_IMPOSTOR_PBR_GLSL
#define HGL_MATERIAL_SOURCE_IMPOSTOR_PBR_GLSL

#include "module/interface/material_source_interface.glsl"
#include "module/provider/impostor/impostor_reconstruction.glsl"

float ImpostorSampleCoverage(ImpostorReconstructionContext ctx, vec2 uv)
{
    float coverage = Sample2DArray(ctx.base_color_handle, NearestSampler,
                                   uv, float(ctx.layer)).a;
    if (ImpostorHasDepth(ctx) && ctx.meta.depth_range.z > 0.5)
    {
        const float depth_coverage = Sample2DArray(ctx.depth_handle, NearestSampler,
                                                   uv, float(ctx.layer)).g;
        coverage *= depth_coverage;
    }
    return clamp(coverage, 0.0, 1.0);
}

MaterialSourceOutput EvalMaterialSource(MaterialSourceInput source_input)
{
    const ImpostorReconstructionContext ctx =
        LoadImpostorReconstructionContext(source_input.dataIndex);
    const vec2 uv = source_input.surface.uv0;
    uint layers[3] = uint[3](ctx.layer, 0u, 0u);
    float weights[3] = float[3](1.0, 0.0, 0.0);
    if ((ctx.inst.flags & 0x80000000u) != 0u)
    {
        layers[1] = ctx.inst.flags & 0x7FFu;
        layers[2] = (ctx.inst.flags >> 11u) & 0x7FFu;
        weights[1] = clamp(ctx.inst.pixel_size[0], 0.0, 1.0);
        weights[2] = clamp(ctx.inst.pixel_size[1], 0.0, 1.0 - weights[1]);
        weights[0] = 1.0 - weights[1] - weights[2];
    }
    vec4 base_sample = vec4(0.0);
    vec4 material_sample = vec4(0.0);
    vec4 emissive_sample = vec4(0.0);
    float total_weight = 0.0;
    float total_alpha = 0.0;
    MaterialSourceOutput material_result;
    for (uint i = 0u; i < 3u; ++i)
    {
        if (weights[i] <= 0.0)
            continue;
        const float layer = float(layers[i]);
        const vec4 b = Sample2DArray(ctx.base_color_handle, NearestSampler, uv, layer);
        const vec4 m = Sample2DArray(ctx.material_handle, NearestSampler, uv, layer);
        const vec4 e = Sample2DArray(ctx.emissive_handle, NearestSampler, uv, layer);
        float cov = b.a;
        if (ImpostorHasDepth(ctx) && ctx.meta.depth_range.z > 0.5)
        {
            const vec4 d = Sample2DArray(ctx.depth_handle, NearestSampler, uv, layer);
            cov *= d.g;
        }
        cov = clamp(cov, 0.0, 1.0);
        base_sample += b * weights[i];
        material_sample += m * weights[i];
        emissive_sample += e * weights[i];
        total_weight += weights[i];
        total_alpha += cov * weights[i];
    }
    if (total_weight > 1.0e-5)
    {
        base_sample /= total_weight;
        material_sample /= total_weight;
        emissive_sample /= total_weight;
    }
    material_result.baseColor = base_sample.rgb;
    material_result.metallic = clamp(material_sample.g, 0.0, 1.0);
    material_result.roughness = clamp(material_sample.r, 0.04, 1.0);
    material_result.fresnel = clamp(emissive_sample.a, 0.0, 1.0);
    material_result.normalScale = 1.0;
    material_result.ao = clamp(material_sample.b, 0.0, 1.0);
    material_result.emissive = emissive_sample.rgb;
    material_result.alpha = total_weight > 1.0e-5 ? clamp(total_alpha / total_weight, 0.0, 1.0) : 0.0;
    material_result.clearCoat = 0.0;
    material_result.clearCoatRoughness = 0.0;
    material_result.sheenColor = vec3(0.0);
    material_result.sheenRoughness = 0.0;
    material_result.anisotropy = 0.0;
    const float subsurf = clamp(1.0 - material_sample.a, 0.0, 1.0);
    material_result.subsurfacePower = subsurf;
    material_result.thickness = subsurf;
    return material_result;
}

float EvalMaterialAlpha(MaterialSourceInput source_input)
{
    const ImpostorReconstructionContext ctx =
        LoadImpostorReconstructionContext(source_input.dataIndex);
    if ((ctx.inst.flags & 0x80000000u) == 0u)
        return ImpostorSampleCoverage(ctx, source_input.surface.uv0);
    const uint l1 = ctx.inst.flags & 0x7FFu;
    const uint l2 = (ctx.inst.flags >> 11u) & 0x7FFu;
    const float w1 = clamp(ctx.inst.pixel_size[0], 0.0, 1.0);
    const float w2 = clamp(ctx.inst.pixel_size[1], 0.0, 1.0 - w1);
    const float w0 = 1.0 - w1 - w2;
    float a0 = Sample2DArray(ctx.base_color_handle, NearestSampler, source_input.surface.uv0, float(ctx.layer)).a;
    float a1 = Sample2DArray(ctx.base_color_handle, NearestSampler, source_input.surface.uv0, float(l1)).a;
    float a2 = Sample2DArray(ctx.base_color_handle, NearestSampler, source_input.surface.uv0, float(l2)).a;
    if (ImpostorHasDepth(ctx) && ctx.meta.depth_range.z > 0.5)
    {
        a0 *= Sample2DArray(ctx.depth_handle, NearestSampler, source_input.surface.uv0, float(ctx.layer)).g;
        a1 *= Sample2DArray(ctx.depth_handle, NearestSampler, source_input.surface.uv0, float(l1)).g;
        a2 *= Sample2DArray(ctx.depth_handle, NearestSampler, source_input.surface.uv0, float(l2)).g;
    }
    return clamp(w0 * a0 + w1 * a1 + w2 * a2, 0.0, 1.0);
}

#endif // HGL_MATERIAL_SOURCE_IMPOSTOR_PBR_GLSL
