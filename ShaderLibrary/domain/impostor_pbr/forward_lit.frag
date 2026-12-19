#version 450
// ImpostorPBR 域 · ForwardColor pass 物理固定主着色器。
//
// 从捕获通道重建模型局部表面，变换到世界后复用现有 ForwardLit 光照模块
// （方向光、天光环境、PBR 能量模型），并把重建世界位置经当前相机 VP 投影
// 写成 gl_FragDepth（Vulkan ZO [0,1]）。coverage discard 先于深度写入。
#include "domain/root_bindings.glsl"
#include "contract/descriptor_macros.glsl"
#include "contract/sampler_presets.glsl"
#include "module/descriptor/bindless_textures.glsl"
#include "module/descriptor/ssbo/instance_impostor_binding.glsl"
#include "module/provider/impostor/impostor_reconstruction.glsl"
#include "generated/frag_options.glsl"
#include "module/interface/surface_interface.glsl"
#include "module/interface/pass_environment_interface.glsl"
#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/provider/sky/sky_atmosphere.glsl"
#include "module/provider/diffuse_light/diffuse_light_lambert.glsl"
#include "module/provider/specular_light/specular_light_cook_torrance.glsl"
#include "module/provider/clearcoat_light/clearcoat_light_none.glsl"
#include "module/provider/sheen_light/sheen_light_none.glsl"
#include "module/provider/subsurface_light/subsurface_light_wrap.glsl"
#include "module/provider/shadow/shadow_pcf.glsl"
#include "module/provider/ambient_occlusion/ambient_occlusion_identity.glsl"
#include "module/provider/lighting_model/lighting_model_pbr.glsl"
#include "module/provider/material_source/material_source_impostor_pbr.glsl"
#include "module/provider/ntb/ntb_impostor_normal.glsl"
#include "module/provider/output_policy/output_policy_forward.glsl"
#include "module/provider/surface/surface_material.glsl"
#include "module/interface/alpha_compositor.glsl"

#define HGL_FRAGMENT_INPUT_VARYINGS
#include "module/stage/interstage_varying.glsl"

layout(location=0) out vec4 outColor;

void WriteMaterialOutput(vec4 value)
{
    outColor = value;
}

void main()
{
    const uint materialDataIndex = fragDataIndexID;
    const ImpostorReconstructionContext impostor_ctx =
        LoadImpostorReconstructionContext(materialDataIndex);

    float linear_depth = 0.0;
    vec3 reconstructed_world_pos;
    vec3 reconstructed_world_normal;
    if ((impostor_ctx.inst.flags & 0x80000000u) != 0u)
    {
        ImpostorReconstructBlendedSurface(impostor_ctx, fragUV0,
                                          reconstructed_world_pos, reconstructed_world_normal);
    }
    else
    {
        reconstructed_world_pos = ImpostorReconstructWorldPosition(
            impostor_ctx, fragWorldPos, fragUV0, linear_depth);
        reconstructed_world_normal = ImpostorReconstructWorldNormal(impostor_ctx, fragUV0);
    }

    SurfaceInput si;
    si.worldPos = reconstructed_world_pos;
    si.worldNormal = reconstructed_world_normal;
    si.uv0 = fragUV0;
    si.uv1 = vec2(0.0);
    si.vertexColor = vec4(1.0);
    si.viewDir = normalize(camera.camera_world_pos - reconstructed_world_pos);
    si.screenPos = gl_FragCoord.xy;
    si.luminance = 1.0;
    si.styleID = 0u;

    const SurfaceOutput surface = EvalSurface(si, materialDataIndex);
    const float impostor_coverage = EvalAlpha(si, materialDataIndex);
#if defined(HGL_ALPHA_TEST)
    if (impostor_coverage < impostor_ctx.meta.depth_range.w)
        discard;
#elif defined(HGL_ALPHA_DITHER)
    HGLApplyAlpha(clamp(impostor_coverage * InstanceCrossfadeAlpha(impostor_ctx.inst.flags), 0.0, 1.0));
#endif

    // Coverage discard has completed; project reconstructed world position into
    // the active camera's Vulkan ZO depth range for depth testing/writing.
    const vec4 clip = camera.vp * vec4(reconstructed_world_pos, 1.0);
    if (clip.w > 1.0e-6)
        gl_FragDepth = clamp(clip.z / clip.w, 0.0, 1.0);
    else
        discard;

    const vec4 finalColor =
        EvalPassEnvironment(PassEnvironmentInput(si, surface, materialDataIndex));
    WriteMaterialOutput(finalColor);
}
