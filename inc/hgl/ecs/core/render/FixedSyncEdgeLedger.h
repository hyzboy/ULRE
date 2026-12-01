#pragma once

#include <cstdint>

namespace hgl::ecs
{
    /**
     * 固定路径同步边台账（FixedSyncEdgeLedger）
     *
     * 本头文件是 `doc/resource-sync-mrt-edge-ledger.md` §3/§4 的**代码实体**：
     * 文档里的边 id、当前证据状态、以及「回退白名单」过去只存在于 markdown，
     * 没有任何代码消费它，因此“automatic 模式下哪些 legacy 屏障是允许的”无法被
     * 单元测试或运行时校验。这里把它变成可查询的数据，并由
     * `FramePassScheduler::AuditAutomaticScope()` 在 `Execute()` 里消费。
     *
     * 规则（与文档一致，不得放宽）：
     * - `Automatic`：`VkSyncAuto` 生效时必须由计划器独占（M-02/M-03/M-04），
     *   与 legacy 混发等于半接管，禁止。
     * - `LegacyWhitelisted`：允许在 auto 开启时继续走 legacy 的**唯一**集合，
     *   且每条都要有可证明的理由（external 语义、每帧 discard、present 固定语义、target 隔离）。
     * - `LegacyPendingProof`：目前是 legacy，但**理由尚未被证明**，只允许出现在
     *   非主帧路径（批次 D 的捕获读回），不得作为主帧 auto 的豁免。
     * - `External`：由 fence / lane / 队列完成承担，不属于计划器职责。
     * - `Unknown`：无人声明、无人负责（M-10 采样器隐式读、C-04 帧身份、C-05 MRT 成组）。
     *   **禁止**用白名单把它当成「已覆盖」；依赖它的帧只能整帧回退。
     *
     * 纯 CPU、无引擎依赖：运行时与单元测试共用同一份表，避免两套结论。
     */

    enum class FixedSyncEdge : uint8_t
    {
        // ── 主帧（M）──
        M01_SwapchainAcquireToFirstWrite = 0,  ///< M-01 acquire → 首 pass 写颜色
        M02_AttachmentInitialLayout,           ///< M-02 颜色附件 UNDEFINED→COLOR_ATTACHMENT
        M03_ColorAttachmentToSample,           ///< M-03 颜色附件 COLOR→SHADER_READ（跨 pass 采样）
        M04_DepthAttachmentTwoPhase,           ///< M-04 深度附件 ATTACH↔READ_ONLY（two-phase）
        M05_CullBufferWriteToDrawRead,         ///< M-05 cull compute 写 → draw 读（indirect buffer）
        M06_HZBEarlyToMainLateSameFrame,       ///< M-06 HZBEarly 写 → MainLateCull 读（同帧）
        M07_HZBFinalCrossFrame,                ///< M-07 HZBFinal(N) → HZBEarly(N+1)（跨帧）
        M08_LastPassToPresentSrc,              ///< M-08 末 pass → PRESENT_SRC
        M09_SubmitToNextFrameFence,            ///< M-09 提交 → 下一帧 WaitFence
        M10_ShaderImplicitSamplerRead,         ///< M-10 shader 采样器隐式读（纹理/bindless）

        // ── 子 pass / 车道（O）──
        O01_MainLaneWaitsForSubPass,          ///< O-01 主帧在途 → 子 pass 写同一资源
        O02_SubPassCpuFenceWait,              ///< O-02 子 pass CPU 侧 WaitFence
        O03_SubPassAttachmentLayout,          ///< O-03 子 pass 内附件布局
        O04_SubPassTargetFinalLayout,         ///< O-04 子 pass 结束 → 目标收尾布局
        O05_CSMCascadeIsolation,              ///< O-05 CSM 级联之间的同资源复用

        // ── 捕获 / 读回（C）──
        C01_AttachmentFinalToReadback,        ///< C-01 附件终态 → readback cmd
        C02_ReadbackSubmitToCpuFetch,         ///< C-02 readback submit → CPU 取数据
        C03_CaptureTimingGate,                ///< C-03 捕获时机门
        C04_FrameIdentityAttribution,         ///< C-04 帧身份归属
        C05_MRTAttachmentGrouping,            ///< C-05 多附件同帧成组
        C06_CaptureBackpressureBudget,        ///< C-06 捕获容量背压
        C07_RequestLifecycle,                 ///< C-07 请求生命周期

        Count
    };

    enum class FixedSyncEdgeState : uint8_t
    {
        Automatic,          ///< auto 模式下必须由计划器独占
        LegacyWhitelisted,  ///< 已证明：auto 开启时允许保持 legacy
        LegacyPendingProof, ///< legacy 但理由未证明（不进主帧白名单）
        External,           ///< fence / lane / 队列完成，非计划器职责
        Unknown,            ///< 无人声明或无人负责，禁止当作已覆盖
    };

    inline FixedSyncEdgeState GetFixedSyncEdgeState(const FixedSyncEdge edge)
    {
        switch(edge)
        {
        case FixedSyncEdge::M01_SwapchainAcquireToFirstWrite: return FixedSyncEdgeState::LegacyWhitelisted;
        case FixedSyncEdge::M02_AttachmentInitialLayout:      return FixedSyncEdgeState::Automatic;
        case FixedSyncEdge::M03_ColorAttachmentToSample:      return FixedSyncEdgeState::Automatic;
        case FixedSyncEdge::M04_DepthAttachmentTwoPhase:      return FixedSyncEdgeState::Automatic;
        case FixedSyncEdge::M05_CullBufferWriteToDrawRead:    return FixedSyncEdgeState::LegacyWhitelisted;
        case FixedSyncEdge::M06_HZBEarlyToMainLateSameFrame:  return FixedSyncEdgeState::Automatic;
        case FixedSyncEdge::M07_HZBFinalCrossFrame:           return FixedSyncEdgeState::Automatic;
        case FixedSyncEdge::M08_LastPassToPresentSrc:         return FixedSyncEdgeState::LegacyWhitelisted;
        case FixedSyncEdge::M09_SubmitToNextFrameFence:       return FixedSyncEdgeState::External;
        case FixedSyncEdge::M10_ShaderImplicitSamplerRead:    return FixedSyncEdgeState::Unknown;

        case FixedSyncEdge::O01_MainLaneWaitsForSubPass:      return FixedSyncEdgeState::External;
        case FixedSyncEdge::O02_SubPassCpuFenceWait:          return FixedSyncEdgeState::External;
        case FixedSyncEdge::O03_SubPassAttachmentLayout:      return FixedSyncEdgeState::Automatic;
        case FixedSyncEdge::O04_SubPassTargetFinalLayout:     return FixedSyncEdgeState::LegacyPendingProof;
        case FixedSyncEdge::O05_CSMCascadeIsolation:          return FixedSyncEdgeState::LegacyWhitelisted;

        case FixedSyncEdge::C01_AttachmentFinalToReadback:    return FixedSyncEdgeState::LegacyWhitelisted;
        case FixedSyncEdge::C02_ReadbackSubmitToCpuFetch:     return FixedSyncEdgeState::External;
        case FixedSyncEdge::C03_CaptureTimingGate:            return FixedSyncEdgeState::LegacyWhitelisted;
        case FixedSyncEdge::C04_FrameIdentityAttribution:     return FixedSyncEdgeState::Unknown;
        case FixedSyncEdge::C05_MRTAttachmentGrouping:        return FixedSyncEdgeState::Unknown;
        case FixedSyncEdge::C06_CaptureBackpressureBudget:    return FixedSyncEdgeState::LegacyPendingProof;
        case FixedSyncEdge::C07_RequestLifecycle:             return FixedSyncEdgeState::LegacyPendingProof;

        case FixedSyncEdge::Count:
        default:                                              return FixedSyncEdgeState::Unknown;
        }
    }

    /**
     * 白名单判定（台账 §4）：`VkSyncAuto` 开启时，该边是否允许继续由 legacy 承担。
     *
     * 集合是 §4 那段文本的代码实体，逐项照搬，**不得放宽**：
     * `M-01 M-05 M-08 M-09 O-01 O-02 O-05 C-01 C-02 C-03`。
     * §3 里 `external` 语义的边（M-09/O-01/O-02/C-02）也在其中 —— 它们本就不由计划器负责。
     * `Automatic`（M-02/M-03/M-04/O-03/M-06/M-07）、`LegacyPendingProof`（O-04/C-06/C-07）
     * 与 `Unknown`（M-10/C-04/C-05）一律 false。
     */
    inline bool IsFixedSyncEdgeLegacyWhitelisted(const FixedSyncEdge edge)
    {
        switch(edge)
        {
        case FixedSyncEdge::M01_SwapchainAcquireToFirstWrite: return true;
        case FixedSyncEdge::M05_CullBufferWriteToDrawRead:    return true;
        case FixedSyncEdge::M08_LastPassToPresentSrc:         return true;
        case FixedSyncEdge::M09_SubmitToNextFrameFence:       return true;   // external
        case FixedSyncEdge::O01_MainLaneWaitsForSubPass:      return true;   // external
        case FixedSyncEdge::O02_SubPassCpuFenceWait:          return true;   // external
        case FixedSyncEdge::O05_CSMCascadeIsolation:          return true;
        case FixedSyncEdge::C01_AttachmentFinalToReadback:    return true;
        case FixedSyncEdge::C02_ReadbackSubmitToCpuFetch:     return true;   // external
        case FixedSyncEdge::C03_CaptureTimingGate:            return true;

        default:                                              return false;
        }
    }

    /// 该边是否属于「auto 生效就必须由计划器独占」的集合（M-02/M-03/M-04/O-03）。
    inline bool IsFixedSyncEdgePlannerExclusive(const FixedSyncEdge edge)
    {
        return GetFixedSyncEdgeState(edge) == FixedSyncEdgeState::Automatic;
    }

    /// 证据缺失的边（M-10 / C-04 / C-05）：不得因白名单而被视为已覆盖。
    inline bool IsFixedSyncEdgeUnknown(const FixedSyncEdge edge)
    {
        return GetFixedSyncEdgeState(edge) == FixedSyncEdgeState::Unknown;
    }

    inline const char *FixedSyncEdgeName(const FixedSyncEdge edge)
    {
        switch(edge)
        {
        case FixedSyncEdge::M01_SwapchainAcquireToFirstWrite: return "M-01";
        case FixedSyncEdge::M02_AttachmentInitialLayout:      return "M-02";
        case FixedSyncEdge::M03_ColorAttachmentToSample:      return "M-03";
        case FixedSyncEdge::M04_DepthAttachmentTwoPhase:      return "M-04";
        case FixedSyncEdge::M05_CullBufferWriteToDrawRead:    return "M-05";
        case FixedSyncEdge::M06_HZBEarlyToMainLateSameFrame:  return "M-06";
        case FixedSyncEdge::M07_HZBFinalCrossFrame:           return "M-07";
        case FixedSyncEdge::M08_LastPassToPresentSrc:         return "M-08";
        case FixedSyncEdge::M09_SubmitToNextFrameFence:       return "M-09";
        case FixedSyncEdge::M10_ShaderImplicitSamplerRead:    return "M-10";
        case FixedSyncEdge::O01_MainLaneWaitsForSubPass:      return "O-01";
        case FixedSyncEdge::O02_SubPassCpuFenceWait:          return "O-02";
        case FixedSyncEdge::O03_SubPassAttachmentLayout:      return "O-03";
        case FixedSyncEdge::O04_SubPassTargetFinalLayout:     return "O-04";
        case FixedSyncEdge::O05_CSMCascadeIsolation:          return "O-05";
        case FixedSyncEdge::C01_AttachmentFinalToReadback:    return "C-01";
        case FixedSyncEdge::C02_ReadbackSubmitToCpuFetch:     return "C-02";
        case FixedSyncEdge::C03_CaptureTimingGate:            return "C-03";
        case FixedSyncEdge::C04_FrameIdentityAttribution:     return "C-04";
        case FixedSyncEdge::C05_MRTAttachmentGrouping:        return "C-05";
        case FixedSyncEdge::C06_CaptureBackpressureBudget:    return "C-06";
        case FixedSyncEdge::C07_RequestLifecycle:             return "C-07";
        case FixedSyncEdge::Count:
        default:                                              return "?";
        }
    }

    inline const char *FixedSyncEdgeStateName(const FixedSyncEdgeState state)
    {
        switch(state)
        {
        case FixedSyncEdgeState::Automatic:          return "automatic";
        case FixedSyncEdgeState::LegacyWhitelisted:  return "legacy_whitelisted";
        case FixedSyncEdgeState::LegacyPendingProof: return "legacy_pending_proof";
        case FixedSyncEdgeState::External:           return "external";
        case FixedSyncEdgeState::Unknown:
        default:                                     return "unknown";
        }
    }

    /// 台账边总数（测试用来断言表被完整覆盖，防止以后加边漏配状态）。
    constexpr uint32_t kFixedSyncEdgeCount = static_cast<uint32_t>(FixedSyncEdge::Count);

}   // namespace hgl::ecs
