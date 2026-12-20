// @ulre begin
// @ulre name material_source_impostor_pbr
// @ulre kind Utility
// @ulre priority 0
// @ulre slot material_source_provider
// @ulre require ProducedSemantic UV0
// @ulre sampler_reference Nearest
// @ulre sampler_reference Linear
// @ulre uses material_source_interface
// @ulre uses bindless_textures
// @ulre uses instance_impostor_binding
// @ulre uses impostor_reconstruction
// @ulre end
// PBR surface source for captured Impostor channels.
// BaseColor: linear RGB + coverage A; Material: R=roughness,G=metallic,B=AO;
// Emissive: RGB + fresnel A. Coverage and depth stay nearest texel to keep
// silhouette/depth consistency; color, material and emissive use bilinear
// filtering to avoid magnified block artifacts.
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
    vec3 base_color = vec3(0.0);
    vec3 emissive = vec3(0.0);
    vec3 material_value = vec3(0.0);
    float material_alpha = 0.0;
    float fresnel = 0.0;
    float coverage_sum = 0.0;
    for (uint slot = 0u; slot < 3u; ++slot)
    {
        const ImpostorBlendSample smp = ImpostorLoadBlendSample(ctx, uv, slot);
        if (!smp.valid)
            continue;
        const float layer = float(smp.layer);
        const vec4 b = Sample2DArray(ctx.base_color_handle, LinearSampler, smp.uv, layer);
        const vec4 m = Sample2DArray(ctx.material_handle, LinearSampler, smp.uv, layer);
        const vec4 e = Sample2DArray(ctx.emissive_handle, LinearSampler, smp.uv, layer);
        const float effective_weight = smp.weight * smp.coverage;
        base_color += b.rgb * effective_weight;
        material_value += m.rgb * effective_weight;
        material_alpha += m.a * effective_weight;
        emissive += e.rgb * effective_weight;
        fresnel += e.a * effective_weight;
        coverage_sum += effective_weight;
    }
    if (coverage_sum > 1.0e-5)
    {
        base_color /= coverage_sum;
        material_value /= coverage_sum;
        material_alpha /= coverage_sum;
        emissive /= coverage_sum;
        fresnel /= coverage_sum;
    }
    MaterialSourceOutput material_result;
    material_result.baseColor = base_color;
    material_result.metallic = clamp(material_value.g, 0.0, 1.0);
    material_result.roughness = clamp(material_value.r, 0.04, 1.0);
    material_result.fresnel = clamp(fresnel, 0.0, 1.0);
    material_result.normalScale = 1.0;
    material_result.ao = clamp(material_value.b, 0.0, 1.0);
    material_result.emissive = emissive;
    material_result.alpha = clamp(coverage_sum, 0.0, 1.0);
    material_result.clearCoat = 0.0;
    material_result.clearCoatRoughness = 0.0;
    material_result.sheenColor = vec3(0.0);
    material_result.sheenRoughness = 0.0;
    material_result.anisotropy = 0.0;
    const float subsurf = coverage_sum > 1.0e-5
        ? clamp(1.0 - material_alpha, 0.0, 1.0) : 0.0;
    material_result.subsurfacePower = subsurf;
    material_result.thickness = subsurf;
    return material_result;
}

float EvalMaterialAlpha(MaterialSourceInput source_input)
{
    const ImpostorReconstructionContext ctx =
        LoadImpostorReconstructionContext(source_input.dataIndex);
    float coverage = 0.0;
    for (uint slot = 0u; slot < 3u; ++slot)
    {
        const ImpostorBlendSample smp = ImpostorLoadBlendSample(ctx, source_input.surface.uv0, slot);
        if (smp.valid)
            coverage += smp.weight * smp.coverage;
    }
    return clamp(coverage, 0.0, 1.0);
}

#endif // HGL_MATERIAL_SOURCE_IMPOSTOR_PBR_GLSL
