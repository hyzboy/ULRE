#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/CoreType.h>
#include<hgl/type/EnumUtil.h>
#include<hgl/type/String.h>
#include<hgl/mtl/MaterialRecipe.h>

// ═══════════════════════════════════════════════════════════════════════════════
// DebugViewMode — 引擎内嵌调试视图通道
// ═══════════════════════════════════════════════════════════════════════════════
//
// ## 它解决什么
//
// 排查「画面不对」时，只有最终颜色图等于把「几何 × 材质 × 光照 × 阴影」全乘在一起，
// 任何一环出错都表现为"画面奇怪"。本模式让引擎用**同一批几何、同一批材质行**再画
// 一遍，但把片元输出换成中间量（世界法线 / 基础色 / 表面参数…），从而得到可量化
// 分析的通道图。
//
// ## 实现口径（改这里之前请先读 doc/debug-analysis-and-view-modes.md）
//
// 调试视图在独立离屏目标上绘制：
//
//   · 成像由 `MaterialDomain::DebugAttribute` 领域承担（一份固定的
//     `ShaderLibrary/domain/debug_attribute/debug_attribute.frag`）；
//   · 通道选择走配方的 `compile_defines`（`HGL_DEBUG_VIEW_*`），因此不同通道
//     天然是不同的 program 身份 —— 切回原通道不会串味；
//   · 世界级调度见 `hgl/ecs/support/debug/DebugViewPass.h`，不修改作者配方。
//   · 常规通道复用主帧 GPU 剔除结果；`CullIdentity` 特例在主帧 GPU gather 阶段
//     临时旁路 Entity/Part/Meshlet 空间剔除与 LOD，输出稳定整数身份到 RGBA32_UINT。
//   · 不支持的 Scene 批次按 `DebugViewPolicy` 处理：默认 Partial 跳过并报告
//     `complete=false` 与跳过统计，Strict 整帧失败。2D/Text/Line 等辅助层不进入
//     调试离屏目标，成功 blit 后在主交换链上保留原有绘制。
//   · `Wireframe` 使用真实 `VK_POLYGON_MODE_LINE` 输出固定白色边线（1px），不做
//     实体深度预通道，因此是透视边线而非隐藏线剔除；依赖设备启用 fillModeNonSolid，
//     不可用时报告 `wireframe_raster_unavailable`。
//
// `MeshletID` 与 `GeometryID` 都查同一份 256 色调色板，但取的是不同身份：
//
//   · `MeshletID`  —— meshlet 几何按 descriptor row 上色（实心），直连几何没有
//     meshlet 身份，改用「同一色相 + 单像素点阵」标出「这块没有 Meshlet 数据」；
//   · `GeometryID` —— 纯几何身份图：meshlet 与直连两条路径都按同一个 `geometry_id`
//     取色，因此同一份几何无论走哪条管线都是同一个色相，用来确认「这块几何是谁」、
//     以及两段几何是否被错误合并/错位。
//
// 世界坐标默认由同帧深度与 inverse_vp 反投影。`WorldPosition` 是可选的
// RGBA32F 输出，用于按需直接采样和与深度反投影交叉验证；其实际误差取决于
// shader/interpolation 精度及距离，不承诺固定物理误差。
namespace hgl::mtl
{
    enum class DebugViewMode : uint8
    {
        Off = 0,        ///< 关闭离屏调试视图
        WorldNormal,    ///< 插值顶点世界法线；不是三角形面法线或法线贴图结果
        BaseColor,      ///< PBR 行的 base_color（含 base_color 贴图）
        Surface,        ///< (roughness, metallic, ao)
        Emissive,       ///< 自发光（含 emissive 贴图）
        UV0,            ///< fract(uv0) 映射到 RGB
        WorldPosition,  ///< fragment world position，RGBA32F，alpha 为有效 mask
        ShadingNormal,  ///< StandardOpaque 的法线贴图扰动后世界空间法线
        MeshletID,      ///< Meshlet 全局 descriptor row 通过颜色调色板着色
        CullIdentity,   ///< Entity/generation/Part/Meshlet 的无空间剔除整数身份图
        GeometryID,     ///< 几何 id（MeshDrawParams 行号）调色板着色，两条几何路径同色
        Wireframe,      ///< 真实 polygonMode=LINE 白色透视线框（固定 1px，无实体深度预通道）

        ENUM_CLASS_RANGE(Off, Wireframe)
    };

    constexpr uint32 DebugViewModeCount = static_cast<uint32>(DebugViewMode::RANGE_SIZE);

    /// 稳定名字（配置文件 / JSON-RPC / MCP 参数共用这一份）。
    /// 稳定字符串包括 world_normal、shading_normal 和 world_position。
    const char *GetDebugViewModeName(DebugViewMode mode) noexcept;

    /// 严格解析；未知名返回 false（调用方负责报错，不做静默回退）。
    bool ParseDebugViewMode(const char *name, DebugViewMode &out_mode) noexcept;

    /// 该模式在 `generated/frag_options.glsl` 里发射的宏名；`Off` ⇒ nullptr。
    const char *GetDebugViewCompileDefine(DebugViewMode mode) noexcept;

    /// 是否真的需要切换材质（Off ⇒ false）。
    inline bool IsDebugViewActive(const DebugViewMode mode) noexcept
    {
        return mode != DebugViewMode::Off;
    }

    /// 不支持 Scene 批次的处理策略。
    enum class DebugViewPolicy : uint8
    {
        Partial = 0,    ///< 跳过不支持的批并标记 complete=false（默认）
        Strict          ///< 任意不支持的 Scene 批导致整帧失败
    };

    constexpr uint32 DebugViewPolicyCount = 2u;

    const char *GetDebugViewPolicyName(DebugViewPolicy policy) noexcept;
    bool ParseDebugViewPolicy(const char *name, DebugViewPolicy &out_policy) noexcept;

    // ── 调试配方合成 ────────────────────────────────────────────────────────────
    //
    // 把「一份正常材质配方」变成「同一份材质行、不同解读方式」的调试配方：
    //
    //   · domain 换成 DebugAttribute（领域契约决定顶点语义与片元模板）；
    //   · `base_recipe` 的材质行绑定（material_ssbo_binding）**原样保留** ——
    //     调试通道读的就是这份数据（PBRSurface 行与 StandardOpaque 逐字节同构）；
    //   · 贴图绑定**按 StandardOpaque 槽表过滤后保留** —— 这样「纹理没绑上」在
    //     base_color 通道里表现为纯白（bindless fallback 1.0），而不是整块消失；
    //   · `compile_defines` 只放本通道的那一个宏（覆盖 base 的定义，避免叠加）。
    //
    // 返回 false = 输入非法（mode 为 Off / base_recipe 为空 / 目标领域无契约）。
    bool BuildDebugViewRecipe(DebugViewMode mode,
                              const MaterialRecipe *base_recipe,
                              MaterialRecipe &out_recipe);
}//namespace hgl::mtl
