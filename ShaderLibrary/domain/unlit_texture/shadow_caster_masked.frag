#version 450
// UnlitTexture3D domain masked depth caster for per-instance Texture2DArray layers.
#include "domain/root_bindings.glsl"
#include "domain/unlit_texture_bindings.glsl"
#include "generated/frag_options.glsl"
#include "contract/descriptor_macros.glsl"
#include "module/interface/surface_interface.glsl"
#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/interface/alpha_compositor.glsl"
#include "module/provider/material_source/material_source_texture.glsl"
#include "module/provider/ntb/ntb_none.glsl"
#include "module/provider/surface/surface_material.glsl"

#define HGL_FRAGMENT_INPUT_VARYINGS
#include "module/stage/interstage_varying.glsl"

void main()
{
    SurfaceInput si;
    si.worldPos = vec3(0.0);
    si.worldNormal = vec3(0.0, 0.0, 1.0);
    si.uv0 = fragUV0;
    si.uv1 = vec2(0.0);
    si.vertexColor = vec4(1.0);
    si.viewDir = vec3(0.0, 0.0, 1.0);
    si.screenPos = gl_FragCoord.xy;
    si.luminance = 1.0;
    si.styleID = 0u;
    const uint materialDataIndex = fragDataIndexID;
    HGLApplyAlpha(EvalAlpha(si, materialDataIndex));
}
