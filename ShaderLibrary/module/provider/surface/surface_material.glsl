// @ulre begin
// @ulre name surface_material
// @ulre kind Surface
// @ulre priority 0
// @ulre slot surface_provider
// @ulre provides_capability surface_base_color|surface_normal|surface_metallic|surface_roughness|surface_opacity
// @ulre uses surface_interface
// @ulre uses material_source_interface
// @ulre uses ntb_interface
// @ulre end

#ifndef MATERIAL_SURFACE_GLSL
#define MATERIAL_SURFACE_GLSL

// NTB 相关符号无条件存在：所有使用本模块的模板都把 ntb_provider 声明为必需槽，
// 不需要法线贴图的模板用空对象 module/provider/ntb/ntb_none.glsl 补位（见该文件的说明）。
// 这里不允许再出现 HGL_USE_NTB_PROVIDER 之类的条件编译 —— 换实现 = 换槽模块。
#include "module/interface/surface_interface.glsl"
#include "module/interface/material_source_interface.glsl"
#include "module/interface/ntb_interface.glsl"

#ifndef HGL_COVERAGE_ONLY
SurfaceOutput EvalSurface(SurfaceInput si, uint dataIndex)
{
    MaterialSourceInput sourceInput;
    sourceInput.surface = si;
    sourceInput.dataIndex = dataIndex;
    const MaterialSourceOutput material =
        EvalMaterialSource(sourceInput);

    NTBInput ntbInput;
    ntbInput.surface = si;
    ntbInput.dataIndex = dataIndex;
    ntbInput.normalScale = material.normalScale;
    const vec3 resolvedNormal = GetNTB(ntbInput).N;

    SurfaceOutput surface;
    // Vertex color is a universal multiplicative input. Mesh masters always
    // provide it; the default provider returns white when geometry has no color
    // stream, so ordinary materials retain their previous result.
#if defined(HGL_DEBUG_VIEW_WORLD_NORMAL) || defined(HGL_DEBUG_VIEW_BASE_COLOR) || \
    defined(HGL_DEBUG_VIEW_SURFACE) || defined(HGL_DEBUG_VIEW_EMISSIVE) || \
    defined(HGL_DEBUG_VIEW_UV0) || defined(HGL_DEBUG_VIEW_MESHLET) || \
    defined(HGL_DEBUG_VIEW_GEOMETRY_ID)
    surface.baseColor = material.baseColor;
#else
    surface.baseColor = material.baseColor * si.vertexColor.rgb;
#endif
    surface.normal = resolvedNormal;
    surface.metallic = material.metallic;
    surface.roughness = material.roughness;
    surface.fresnel = material.fresnel;
    surface.ao = material.ao;
    surface.emissive = material.emissive;
#if defined(HGL_DEBUG_VIEW_WORLD_NORMAL) || defined(HGL_DEBUG_VIEW_BASE_COLOR) || \
    defined(HGL_DEBUG_VIEW_SURFACE) || defined(HGL_DEBUG_VIEW_EMISSIVE) || \
    defined(HGL_DEBUG_VIEW_UV0) || defined(HGL_DEBUG_VIEW_MESHLET) || \
    defined(HGL_DEBUG_VIEW_GEOMETRY_ID)
    surface.alpha = 1.0;
#else
    surface.alpha = material.alpha * si.vertexColor.a;
#endif
    // 高级材质参数直通（provider 未提供时恒 0，见 material_source_interface）。
    surface.clearCoat = material.clearCoat;
    surface.clearCoatRoughness = material.clearCoatRoughness;
    surface.sheenColor = material.sheenColor;
    surface.sheenRoughness = material.sheenRoughness;
    surface.anisotropy = material.anisotropy;
    surface.subsurfacePower = material.subsurfacePower;
    surface.thickness = material.thickness;
    return surface;
}
#endif

float EvalAlpha(SurfaceInput si, uint dataIndex)
{
    MaterialSourceInput sourceInput;
    sourceInput.surface = si;
    sourceInput.dataIndex = dataIndex;
    return EvalMaterialAlpha(sourceInput) * si.vertexColor.a;
}

#endif
