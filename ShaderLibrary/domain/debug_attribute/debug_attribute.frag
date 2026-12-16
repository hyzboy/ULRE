#version 450
// DebugAttribute 域 · ForwardColor pass 的**物理固定**主着色器。
//
// 引擎内嵌调试视图：把中间量（世界法线 / 基础色 / 表面参数 / 自发光 / UV）
// 当颜色输出，供 AI Agent 与自动化测试做数值分析。设计见
// doc/debug-analysis-and-view-modes.md。
//
// 通道由 `generated/frag_options.glsl` 里的 `HGL_DEBUG_VIEW_*` 宏在**编译期**
// 选定（来源 = 配方的 compile_defines），本文件不含任何通道分支。
//
// 与 `debug_normal.frag` 的两处刻意差异：
//   1. 数据行绑定用 `standard_opaque_bindings.glsl`（PBRSurface，32B/行）——
//      调试配方**不搬动材质数据行**，读的就是被诊断材质原来那一行；
//   2. 色彩通道不乘顶点色；覆盖判定仍使用主场景的顶点 alpha。

#include "domain/root_bindings.glsl"
#include "domain/standard_opaque_bindings.glsl"
#include "generated/frag_options.glsl"
#include "contract/descriptor_macros.glsl"
#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/interface/surface_interface.glsl"
#include "module/interface/pass_environment_interface.glsl"
#include "module/provider/output_policy/output_policy_flat.glsl"
#include "module/provider/material_source/material_source_debug_attribute.glsl"
#ifdef HGL_DEBUG_VIEW_SHADING_NORMAL
#include "module/provider/ntb/ntb_tangent_vbo_normalmap.glsl"
#else
#include "module/provider/ntb/ntb_none.glsl"
#endif
#include "module/provider/surface/surface_material.glsl"
#include "module/interface/alpha_compositor.glsl"
// 阶段间 varying 的输入声明来自 `module/stage/interstage_varying.glsl` 的片段段：
// 置位哪些语义由 `generated/common_options.glsl` 的 `HGL_VARYING_*` 决定，与网格
// 阶段读的是同一个宏集合，两端口径不可能分叉。
#define HGL_FRAGMENT_INPUT_VARYINGS
#include "module/stage/interstage_varying.glsl"
#ifdef HGL_DEBUG_VIEW_CULL_IDENTITY
layout(location=0) out uvec4 outCullIdentity;
#else
layout(location=0) out vec4 outColor;
void WriteMaterialOutput(vec4 value) { outColor = value; }
#endif

void main()
{
#ifdef HGL_DEBUG_VIEW_CULL_IDENTITY
    outCullIdentity = fragCullIdentity;
#elif defined(HGL_DEBUG_VIEW_WIREFRAME)
    // 真实 polygonMode=LINE 已只光栅化边线片元；此处仅输出固定白色。
    // 保留原批次的 alpha test 语义（dither/混合在 PrepareBatch 已拒绝）。
    SurfaceInput si;
    si.worldPos = fragWorldPos;
    si.worldNormal = vec3(0.0, 0.0, 1.0);
    si.uv0 = fragUV0;
    si.uv1 = vec2(0.0);
#if defined(HGL_ALPHA_TEST) || defined(HGL_ALPHA_DITHER)
    si.vertexColor = fragVertexColor;
    HGLApplyAlpha(EvalAlpha(si, fragDataIndexID));
#else
    si.vertexColor = vec4(1.0);
#endif
    si.viewDir = vec3(0.0, 0.0, 1.0);
    si.screenPos = gl_FragCoord.xy;
    si.luminance = 1.0;
    si.styleID = 0u;
    WriteMaterialOutput(vec4(1.0, 1.0, 1.0, 1.0));
#else
    SurfaceInput si;
    si.worldPos = vec3(0.0);
    si.worldNormal = vec3(0.0, 0.0, 1.0);
    si.uv0 = vec2(0.0);
    si.uv1 = vec2(0.0);
#if defined(HGL_ALPHA_TEST) || defined(HGL_ALPHA_DITHER) || \
    defined(HGL_DEBUG_VIEW_MESHLET) || defined(HGL_DEBUG_VIEW_GEOMETRY_ID)
    si.vertexColor = fragVertexColor;
#else
    si.vertexColor = vec4(1.0);
#endif
    si.viewDir = vec3(0.0, 0.0, 1.0);
    si.screenPos = gl_FragCoord.xy;
    si.luminance = 1.0;
    si.styleID = 0u;
    si.worldPos = fragWorldPos;
    si.viewDir = normalize(camera.camera_world_pos - fragWorldPos);
    si.worldNormal = normalize(fragWorldNormal);
#ifdef HGL_MATERIAL_FACE_NORMAL_FALLBACK
    // 面法线兜底必须排在顶点法线赋值**之后**：它要覆盖掉那条赋值。
    // 顶点格式没有 Normal 时，世界法线通道退化为几何法线 —— 这同样是有意义的
    // 分析对象（分析侧据此区分「顶点法线属性坏了」与「几何本身歪了」）。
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
    HGLApplyAlpha(EvalAlpha(si, materialDataIndex));
#endif
    const vec4 finalColor =
        EvalPassEnvironment(PassEnvironmentInput(si, surface, materialDataIndex));
#ifdef HGL_DEBUG_VIEW_WORLD_POSITION
    WriteMaterialOutput(vec4(si.worldPos, 1.0));
#elif defined(HGL_DEBUG_VIEW_SHADING_NORMAL)
    WriteMaterialOutput(vec4(surface.normal * 0.5 + 0.5, 1.0));
#elif defined(HGL_ALPHA_TEST) || defined(HGL_ALPHA_DITHER)
    WriteMaterialOutput(vec4(finalColor.rgb, 1.0));
#else
    WriteMaterialOutput(HGLComposeColor(vec4(finalColor.rgb, 1.0)));
#endif
#endif
}
