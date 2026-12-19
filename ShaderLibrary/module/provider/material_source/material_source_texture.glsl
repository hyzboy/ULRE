// @ulre begin
// @ulre name material_source_texture
// @ulre kind Utility
// @ulre priority 0
// @ulre slot material_source_provider
// @ulre require ProducedSemantic UV0
// @ulre texture_reference base_color Fragment required
// @ulre sampler_reference Trilinear
// @ulre uses material_source_interface
// @ulre uses bindless_textures
// @ulre uses instance_texture_binding
// @ulre uses texture_projection_2d
// @ulre end

#ifndef TEXTURE_SOURCE_GLSL
#define TEXTURE_SOURCE_GLSL
#include "module/interface/material_source_interface.glsl"
#include "module/descriptor/bindless_textures.glsl"
#ifdef HGL_INSTANCE_TEXTURE_ARRAY
#include "module/descriptor/ssbo/instance_texture_binding.glsl"
#endif
// 投影表示（2D / cubemap / 八面体展开图）的默认实现。若 frag_options 已经按配方
// 里的资源类型选中了另一份 `TextureProjection_*`，三者共用同一个 include guard，
// 这行 include 退化为空操作 —— 采样点的代码因此完全不变，也没有 #if 分支。
#include "module/provider/material_source/texture_projection/texture_projection_2d.glsl"

vec4 SampleMaterialColor(MaterialSourceInput sourceInput)
{
#ifdef HGL_INSTANCE_TEXTURE_ARRAY
    // Batch-level shared bindless handle + per-instance layer. sourceInput.dataIndex
    // is fragDataIndexID (gl_InstanceIndex), i.e. the instance row index here.
    InstanceTextureBindingRef binding = InstanceTextureBindingRef(pc_root.addr_texture_references);
    if (binding.texture_handle == 0u
     || binding.layer_count == 0u
     || binding.instance_transforms == 0ul)
        return vec4(1.0);

    const InstanceTransformData inst =
        InstanceTransformBufferRef(binding.instance_transforms).instances[sourceInput.dataIndex];
    if (inst.texture_layer >= binding.layer_count)
        return vec4(1.0, 0.0, 1.0, 1.0);

    if ((inst.flags & 0x80000000u) == 0u)
        return Sample2DArray(binding.texture_handle, TrilinearSampler,
                             sourceInput.surface.uv0, float(inst.texture_layer));

    const uint l0 = inst.texture_layer;
    const uint l1 = inst.flags & 0x7FFu;
    const uint l2 = (inst.flags >> 11u) & 0x7FFu;
    const float w1 = clamp(inst.pixel_size[0], 0.0, 1.0);
    const float w2 = clamp(inst.pixel_size[1], 0.0, 1.0 - w1);
    const float w0 = 1.0 - w1 - w2;
    vec4 c0 = Sample2DArray(binding.texture_handle, TrilinearSampler, sourceInput.surface.uv0, float(l0));
    vec4 c1 = w1 > 0.0 && l1 < binding.layer_count
        ? Sample2DArray(binding.texture_handle, TrilinearSampler, sourceInput.surface.uv0, float(l1)) : vec4(0.0);
    vec4 c2 = w2 > 0.0 && l2 < binding.layer_count
        ? Sample2DArray(binding.texture_handle, TrilinearSampler, sourceInput.surface.uv0, float(l2)) : vec4(0.0);
    vec4 sum = c0 * (w0 * c0.a) + c1 * (w1 * c1.a) + c2 * (w2 * c2.a);
    float coverage = w0 * c0.a + w1 * c1.a + w2 * c2.a;
    return coverage > 1.0e-4 ? vec4(sum.rgb / coverage, coverage) : vec4(0.0);
#else
    const uvec2 texture_reference =
        MTL_TEX(sourceInput.dataIndex).tex_base_color;
    return SampleMaterialProjected(texture_reference, sourceInput.surface.uv0);
#endif
}

MaterialSourceOutput EvalMaterialSource(MaterialSourceInput sourceInput)
{
    const vec4 color = SampleMaterialColor(sourceInput);
    MaterialSourceOutput materialResult;
    materialResult.baseColor = color.rgb;
    materialResult.metallic = 0.0;
    materialResult.roughness = 1.0;
    materialResult.fresnel = 0.0;
    materialResult.normalScale = 1.0;
    materialResult.ao = 1.0;
    materialResult.emissive = vec3(0.0);
    materialResult.alpha = color.a;
    // 高级材质参数：本 provider 无高级数据 ⇒ 显式清零（下游常量折叠）。
    materialResult.clearCoat = 0.0;
    materialResult.clearCoatRoughness = 0.0;
    materialResult.sheenColor = vec3(0.0);
    materialResult.sheenRoughness = 0.0;
    materialResult.anisotropy = 0.0;
    materialResult.subsurfacePower = 0.0;
    materialResult.thickness = 0.0;
    return materialResult;
}

float EvalMaterialAlpha(MaterialSourceInput sourceInput)
{
    return SampleMaterialColor(sourceInput).a;
}
#endif
