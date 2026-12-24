#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/MaterialDomain.h>
#include <hgl/mtl/CanonicalShaderContract.h>
#include <hgl/type/String.h>
#include <hgl/shader/ShaderSemanticTypes.h>

namespace hgl::mtl
{
    // ═══════════════════════════════════════════════════════════════════════════
    // 领域入口源表（Domain Entry Source）
    // ═══════════════════════════════════════════════════════════════════════════
    //
    // 一个 `MaterialDomain` × pass × 固定表面变体 = 一份**物理固定**的 GLSL 编译单元
    // （`ShaderLibrary/domain/<领域>/<stage>.frag`）。它不含任何 #if 分支选择
    // 「用什么算法」，算法在文件里写死；唯一的可变输入是 `generated/frag_options.glsl`
    // （见 <hgl/mtl/DomainOptions.h>）。
    //
    // 为什么这里只有表、没有拼装：废除 ShaderGen 之后，主着色器**不再是生成物**，
    // 运行时只需要知道「这个领域 + 这个 pass 该编哪个文件」。把这张表放在
    // 数据层（而不是生成器里），发行形态才能照常解析它。
    //
    // 未列入本表的领域 = 尚无固定主着色器 ⇒ 解析失败（不是「回退到 Custom」）。
    // 静默回退会让「忘了写主着色器」变成一个能跑但算法不对的 shader——那比直接
    // 失败更难发现。

    struct DomainEntrySource
    {
        MaterialDomain domain = MaterialDomain::Custom;

        /// 相对 `ShaderLibrary` 的路径，例：
        /// `domain/standard_opaque/forward_lit.frag`
        shader::ShaderIncludePath relative_path;
    };

    /// 解析 (领域, pass 形状, 表面提供者) → 固定的主着色器文件。
    ///
    /// `masked_coverage` 只在深度/阴影 pass 有意义：需要逐像素覆盖判定
    /// （alpha_test / alpha_dither）时走 `shadow_caster_masked.frag`，否则走
    /// 空实现体的 `shadow_caster.frag`。前向 pass 忽略该参数——是否输出 alpha
    /// 由 options 里的 `HGL_ALPHA_OUTPUT` 表达，不需要两份文件。
    ///
    /// 返回 false = 该领域尚无固定主着色器，或该领域不支持此 pass
    /// （例如 Sky 不会出现在深度 pass 里）。调用方必须当成构建失败处理。
    ///
    /// 前向 pass 的文件名**逐领域不同**（StandardOpaque → `forward_lit.frag`）。
    /// Sky 另有两个固定表面实现：默认 `sky_minimal_surface` 与显式
    /// `sky_cube_surface`，通过表面模块名选择独立 master；不支持的提供者硬失败。
    bool ResolveDomainEntrySource(
        MaterialDomain domain,
        ShaderProgramPurpose purpose,
        bool masked_coverage,
        DomainEntrySource &out_entry_source,
        const char *surface_module_name = nullptr) noexcept;

    /// 已实现固定主着色器的领域个数（供门禁穷举核对「表里每项文件都存在」）。
    int GetDomainEntrySourceCount() noexcept;

    /// 按序号取已实现领域（0..GetDomainEntrySourceCount()-1）。
    MaterialDomain GetDomainEntrySourceDomainAt(int index) noexcept;

    /// 该领域是否已经实现固定主着色器（= 在入口源表里）。
    ///
    /// 契约表（`MaterialDomainContract`）声明的是「这个领域**应该**长什么样」，
    /// 入口源表声明的是「这个领域**现在能不能**编出着色器」。两者不同步时，
    /// 配方加载期就应该拒绝，而不是等到运行时构建失败。
    bool HasMaterialDomainEntrySource(MaterialDomain domain) noexcept;

    /// 深度 pass 判定（purpose != ForwardColor）。领域入口源解析与 options profile
    /// 路由必须用同一个判定，否则会解析出文件却在里面写错宏。
    inline constexpr bool IsDomainDepthPurpose(
        const ShaderProgramPurpose purpose) noexcept
    {
        return purpose != ShaderProgramPurpose::ForwardColor;
    }
}//namespace hgl::mtl
