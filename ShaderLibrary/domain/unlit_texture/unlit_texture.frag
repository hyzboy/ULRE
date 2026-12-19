#version 450
// UnlitTexture 域 · ForwardColor pass 的**物理固定**主着色器。
//
// 无光照：表面值直接走 flat_lighting 合成器。表面来源固定是
// `module/provider/material_source/material_source_texture.glsl`（采样 base_color），这也是该领域契约钉死的
// 唯一一张图。
//
// `fragUV0` 落在 **location 3**（`MaterialVertexVaryingConfig` 的 UV0 槽位），
// `fragDataIndexID` 落在 0 且带 flat perprimitiveEXT：本领域**需要**材质私有
// 数据行（贴图引用就在行里），所以必须有 data index 输入。
//
// 必须保留 `#ifdef HGL_MATERIAL_FACE_NORMAL_FALLBACK` 块（即使本领域不做任何
// 法线光照）：生成器对**任何前向 pass** 都无条件发射这块，它决定了
// `si.worldNormal` 是否被填值。删掉它 SPIR-V 会少 64 字节——等价性比对里
// 就是实打实的失败。别「推理掉」看着是死代码的东西。

#include "domain/root_bindings.glsl"
#include "domain/unlit_texture_bindings.glsl"
#include "generated/frag_options.glsl"
#include "contract/descriptor_macros.glsl"
#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/interface/surface_interface.glsl"
#include "module/interface/pass_environment_interface.glsl"
#ifdef HGL_INSTANCE_SHADOW_RECEIVE
#include "module/provider/shadow/shadow_pcf.glsl"
#endif
#include "module/provider/output_policy/output_policy_flat.glsl"
#include "module/provider/material_source/material_source_texture.glsl"
#include "module/provider/ntb/ntb_none.glsl"
#include "module/provider/surface/surface_material.glsl"
#include "module/interface/alpha_compositor.glsl"
// 阶段间 varying 的输入声明来自 `module/stage/interstage_varying.glsl` 的片段段：
// 置位哪些语义由 `generated/common_options.glsl` 的 `HGL_VARYING_*` 决定，与网格
// 阶段读的是同一个宏集合，两端口径不可能分叉。派生量（viewDir / screenPos /
// 面法线兜底）仍在本文件里按领域赋值。
#define HGL_FRAGMENT_INPUT_VARYINGS
#include "module/stage/interstage_varying.glsl"
layout(location=0) out vec4 outColor;
void WriteMaterialOutput(vec4 value) { outColor = value; }

void main()
{
    SurfaceInput si;
    si.worldPos = vec3(0.0);
    si.worldNormal = vec3(0.0, 0.0, 1.0);
#ifdef HGL_INSTANCE_SHADOW_RECEIVE
    si.worldPos = fragWorldPos;
    const vec3 shadow_face_normal = cross(dFdx(fragWorldPos), dFdy(fragWorldPos));
    const float shadow_face_len2 = dot(shadow_face_normal, shadow_face_normal);
    if (shadow_face_len2 > 1e-12)
        si.worldNormal = (gl_FrontFacing ? 1.0 : -1.0)
                       * shadow_face_normal * inversesqrt(shadow_face_len2);
#endif
    si.uv0 = vec2(0.0);
    si.uv1 = vec2(0.0);
#ifdef HGL_INSTANCE_TEXTURE_ARRAY
    // 实例化纹理数组批次（Impostor/卡片/通用实例）没有逐实例自定义色行：
    // fragVertexColor 走 ResolveInstanceCustomColor(gl_InstanceIndex)，这里的
    // gl_InstanceIndex 是批次内实例槽位而非 L2W 行，会误读无关实体的自定义数据
    // （例如同屏模型的 crossfade alpha），使 EvalAlpha 再乘一次 1-w 破坏互补 dither。
    // 实例的权重与层已由 InstanceTextureBindingRef/InstanceCrossfadeAlpha 提供。
    si.vertexColor = vec4(1.0);
#else
    si.vertexColor = fragVertexColor;
#endif
    si.viewDir = vec3(0.0, 0.0, 1.0);
    si.screenPos = gl_FragCoord.xy;
    si.luminance = 1.0;
    si.styleID = 0u;
#ifdef HGL_MATERIAL_FACE_NORMAL_FALLBACK
    // 顶点流不提供法线时的面法线兜底。本领域不做法线光照，但仍可能被
    // 复用型 surface 模块读到 worldNormal，所以保留由 options 选中的这条分支。
    {
        vec3 face_normal_vector =
            cross(dFdx(si.worldPos), dFdy(si.worldPos));
        const float face_normal_length_squared =
            dot(face_normal_vector, face_normal_vector);
        if (face_normal_length_squared > 1e-12)
        {
            face_normal_vector *= inversesqrt(face_normal_length_squared);
            si.worldNormal = gl_FrontFacing
                ? face_normal_vector : -face_normal_vector;
        }
    }
#endif
    si.uv0 = fragUV0;
    const uint materialDataIndex = fragDataIndexID;
    si.styleID = 0u;
    const SurfaceOutput surface = EvalSurface(si, materialDataIndex);
#if defined(HGL_ALPHA_TEST) || defined(HGL_ALPHA_DITHER)
    // 覆盖（coverage）材质：按材质源的 alpha 槽丢弃片元。
    // ⚠ 守卫必须同时覆盖 HGL_ALPHA_DITHER，否则 dither 材质的覆盖判定会被整个
    // 编译掉（dither 由 HGLApplyAlpha 内部的 HGL_ALPHA_DITHER 分支实现）。
    HGLApplyAlpha(EvalAlpha(si, materialDataIndex));
#endif
#if defined(HGL_CARD_SHADOW_LAYER_WRITE)
    {
        const MaterialInstanceAddresses owner_row =
            MaterialInstanceAddressesRef(pc_root.addr_mtl_data_addrs).values[materialDataIndex];
        const uvec2 owner = uvec2(owner_row.shadow_owner_lo, owner_row.shadow_owner_hi);
        if (owner.x == 0u && owner.y == 0u)
            discard;
#if defined(HGL_CARD_SHADOW_LAYER2)
        InstanceTextureBindingRef binding =
            InstanceTextureBindingRef(pc_root.addr_texture_references);
        if (binding.layer1_owner_tex_handle == 0u)
            discard;
        const vec4 first_packed = texelFetch(
            sampler2DArray(bindless_tex[nonuniformEXT(binding.layer1_owner_tex_handle - 1u)],
                           bindless_samp[NearestSampler]),
            ivec3(ivec2(gl_FragCoord.xy), 0), 0);
        const uvec4 first_chunks = uvec4(first_packed + 0.5);
        const uvec2 first_owner = uvec2(
            first_chunks.x | (first_chunks.y << 16u),
            first_chunks.z | (first_chunks.w << 16u));
        if (first_owner == owner)
            discard;
#endif
        WriteMaterialOutput(vec4(
            float(owner.x & 0xFFFFu),
            float((owner.x >> 16u) & 0xFFFFu),
            float(owner.y & 0xFFFFu),
            float((owner.y >> 16u) & 0xFFFFu)));
        return;
    }
#endif
    vec4 finalColor =
        EvalPassEnvironment(PassEnvironmentInput(si, surface, materialDataIndex));
#ifdef HGL_INSTANCE_SHADOW_RECEIVE
    finalColor.rgb *= GetShadowFactor(si, materialDataIndex);
#endif
#if defined(HGL_ALPHA_OUTPUT)
    // `alpha_blend` 的 SRC_ALPHA 取**输出 alpha**，不能写光照 alpha（恒为 1）。
    WriteMaterialOutput(vec4(finalColor.rgb, EvalAlpha(si, materialDataIndex)));
#else
    WriteMaterialOutput(HGLComposeColor(finalColor));
#endif
}
