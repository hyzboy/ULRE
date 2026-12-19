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
    const float layer = float(ctx.layer);

    const vec4 base_sample = Sample2DArray(ctx.base_color_handle,
                                           NearestSampler, uv, layer);
    const vec4 material_sample = Sample2DArray(ctx.material_handle,
                                               NearestSampler, uv, layer);
    const vec4 emissive_sample = Sample2DArray(ctx.emissive_handle,
                                               NearestSampler, uv, layer);

    MaterialSourceOutput material_result;
    material_result.baseColor = base_sample.rgb;
    material_result.metallic = clamp(material_sample.g, 0.0, 1.0);
    material_result.roughness = clamp(material_sample.r, 0.04, 1.0);
    material_result.fresnel = clamp(emissive_sample.a, 0.0, 1.0);
    material_result.normalScale = 1.0;
    material_result.ao = clamp(material_sample.b, 0.0, 1.0);
    material_result.emissive = emissive_sample.rgb;
    material_result.alpha = ImpostorSampleCoverage(ctx, uv);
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
    return ImpostorSampleCoverage(ctx, source_input.surface.uv0);
}

#endif // HGL_MATERIAL_SOURCE_IMPOSTOR_PBR_GLSL
