/// @file GpuCullContract.h
/// GPU 驱动架构与 ECS 批处理的结构常量真源。
///
/// 这些数字同时出现在 CPU 侧（`GPUCullSystem` / `EntityGPU` 的 `static constexpr`）和
/// GLSL 侧（`entity_gpu.glsl` / `entity_gpu_cull.glsl` 的 `#define`）。此前两侧各写一遍，
/// 只有回归门用**文本正则**抓取值做字符串对拍——改错一侧可能因为提取样式变化而漏检。
///
/// ⚠ 计数类（`*Count`）用「单值枚举」表达：GLSL 侧是普通 `#define`，C++ 侧读
///   `EntityGpuSlotCount::Count`。之所以不用 `static constexpr`，是因为 Clang AST JSON
///   只给 `EnumConstantDecl` 带求值结果，`VarDecl` 不带 —— 用枚举可以零歧义地取到值。

#pragma once

#include <cstdint>

#include <hgl/shader/contract/ShaderContractMacros.h>

namespace hgl::shader::contract
{
    /// 实体 GPU 槽位数（GLSL 宏 `ENTITY_GPU_SLOT_COUNT`）。
    ///
    /// `EntityGPU` 的 `type[16]` / `row[16]` 定长数组按此声明；必须 ≥ `COMPONENT_TYPE_COUNT`。
    enum class HGL_SHADER_ENUM EntityGpuSlotCount : uint32_t
    {
        Count = 16,
    };

    /// 竞技场（arena）按 pass 分扇区的份数（GLSL 宏 `ULRE_ARENA_PASSES`）。
    ///
    /// 两遍的绘制集不同 ⇒ 各写各的扇区：扇区 0 = 主帧 pass，扇区 1 = 阴影 pass。
    /// 必须与 `hgl::scene::RenderPassSlot::Count` 相等。
    enum class HGL_SHADER_ENUM ArenaPassCount : uint32_t
    {
        Passes = 2,
    };

    /// Physical output streams are independent from the material/view pass slots.
    enum class HGL_SHADER_ENUM CullOutputStream : uint32_t
    {
        MainEarly = 0,
        Shadow = 1,
        MainLate = 2,
        Count = 3,
    };

    /// Cull phase selected for a single GPU dispatch.
    enum class HGL_SHADER_ENUM CullPhaseMode : uint32_t
    {
        SinglePhase = 0,
        TwoPhaseEarly = 1,
        TwoPhaseLate = 2,
    };

    /// 诊断缓冲头清零策略（P5-A）：单阶段或 Early 起始一次采集；Late 必须
    /// **保留** Early 的 count/overflow 并以 atomicAdd 追加，否则会覆盖前序记录。
    inline constexpr bool ShouldResetCullDiagnosticHeader(
        const CullPhaseMode phase,
        const CullOutputStream stream)
    {
        return phase == CullPhaseMode::SinglePhase
            || stream == CullOutputStream::MainEarly;
    }

    /// Material's participation class for the opaque depth prepass.
    enum class HGL_SHADER_ENUM MaterialDepthPrepassRole : uint32_t
    {
        None = 0u,
        OpaqueDepthOnly = 1u,
        AlphaTestDepth = 2u,
    };

    /// High-bit encoding inside BatchInfoRow::dispatch_flags for the depth role.
    enum class HGL_SHADER_ENUM BatchDispatchFlag : uint32_t
    {
        DepthPrepassRoleShift = 8u,
        DepthPrepassRoleMask = 0x300u,
    };

    /// Per-draw switches consumed by mesh/task shaders.
    enum class HGL_SHADER_ENUM DrawPassFlag : uint32_t
    {
        EnableMeshletHiz = 1u,
        LateStream = 2u,
    };

    /// ModelExpansionArena::flags bits shared by ECS culling and mesh/task shaders.
    enum class HGL_SHADER_ENUM ModelExpansionFlag : uint32_t
    {
        Enabled     = 1u,
        CullBypass  = 2u,
        DiagnosticCumulative = 4u,
        DiagnosticIsolated = 8u,
        DiagnosticRecords = 256u,
        DiagnosticStageShift = 4u,
        DiagnosticStageMask = 15u,
        FaultWrongZComparison = 512u,
        FaultShrinkBounds = 1024u,
        FaultReverseCone = 2048u,
        FaultForceHZBMiss = 4096u,
        FaultForceMip0 = 8192u,
        FaultWrongIdentity = 16384u,
        FaultWrongWorldTransform = 32768u,
    };

    /// Validity bits for ModelExpansionArena::history_flags.
    enum class HGL_SHADER_ENUM ModelExpansionHistoryFlag : uint32_t
    {
        Valid = 1u,
    };

    /// 批的 dispatch 档（随 `BatchInfoRow.topology` 下发，GLSL 宏 `TOPOLOGY_*`）。
    ///
    /// 决定 gather 阶段的线程数公式：三角形按顶点组，线按段数（每线程 1 段）。
    enum class HGL_SHADER_ENUM BatchTopology : uint32_t
    {
        Triangles = 0,   ///< 顶点组 → 三角形（VertexPassthrough）
        Lines     = 1,   ///< 段 → quad（LineQuad）
    };

    /// 批的 Mesh Shader 派发单位（随 BatchInfoRow.dispatch_mode 下发）。
    enum class HGL_SHADER_ENUM BatchDispatchMode : uint32_t
    {
        Direct  = 0,     ///< VertexPassthrough：按顶点组数派发
        Meshlet = 1,     ///< Task + Mesh：按 Meshlet WorkItem 数派发
    };

    /// MeshletDescriptorRow::packed_counts bits 16..23 select the geometry decoder.
    enum class HGL_SHADER_ENUM MeshletGeometryFormat : uint32_t
    {
        Standard = 0,    ///< meshoptimizer vertex/triangle tables
        DGF      = 1,    ///< AMD Dense Geometry Format decoder slot
    };

    /// Maximum survivors compacted by one Task workgroup into its shared payload.
    enum class HGL_SHADER_ENUM MeshletTaskPayloadCapacity : uint32_t
    {
        MaxSurvivors = 32,
    };

    /// Meshlet WorkItem flags; only safe for the matching material/transform contract.
    enum class HGL_SHADER_ENUM MeshletWorkItemFlag : uint32_t
    {
        AllowBackfaceConeCulling = 1u,
        ClusterSelection = 2u,
    };

    /// GPU 侧句柄哨兵（GLSL 宏 `INVALID_HANDLE`）。
    ///
    /// `TransformDataStorage` / `BoundingBoxDataStorage` 的 `INVALID_HANDLE = UINT32_MAX`，
    /// 计算着色器读父索引时必须用同一个哨兵比较。
    enum class HGL_SHADER_ENUM GpuHandleSentinel : uint32_t
    {
        InvalidHandle = 0xFFFFFFFFu,
    };
}//namespace hgl::shader::contract
