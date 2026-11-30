#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/String.h>
#include <cstdint>

namespace hgl::ecs
{
    enum class CullDiagnosticFault : uint8_t
    {
        None,
        ZeroHZB,
        StaleHZB,
        WrongZComparison,
        MissingOddMipEdge,
        WrongWorldTransform,
        WrongIdentityMapping
    };

    struct CullDiagnosticFaultEvidence
    {
        bool zero_hzb = false;
        bool stale_hzb = false;
        bool wrong_z_comparison = false;
        bool missing_odd_mip_edge = false;
        bool wrong_world_transform = false;
        bool wrong_identity_mapping = false;
    };

    class CullDiagnosticComparator
    {
    public:
        static bool ParseFaultName(const hgl::AnsiString &name,
                                   uint32_t &out_fault_mask);
        /// 解析逗号/竖线/空白分隔的故障名列表（`none` 合法且贡献 0）。
        /// 任一名称非法即返回 false 并把输出清零，避免拼写错误被静默当成"无故障"。
        static bool ParseFaultList(const hgl::AnsiString &list,
                                   uint32_t &out_fault_mask);
        static bool ValidateFaultMask(uint32_t fault_mask);

        static bool ExtractVisibleIdentitiesFromRefID(
            const uint32_t *raw_rgba32u,
            uint32_t pixel_count,
            hgl::ValueArray<CullDiagnosticIdentity> &out_visible);

        static bool CompareVisibleToRejected(
            const hgl::ValueArray<CullDiagnosticIdentity> &baseline_visible,
            const hgl::ValueArray<CullDiagnosticIdentity> &rejected,
            hgl::ValueArray<CullDiagnosticIdentity> &out_misculled);

        /// 两阶段联合判定：Early 拒绝但 Late 补画不算误剔除；
        /// 只有 Baseline 可见且最终仍被拒绝（Early+Late 双拒绝，或单阶段拒绝）才计入。
        /// D2 口径：Baseline 可见但在决策集中找不到任何匹配观测（含不同代际、
        /// 缺阶段、截断）计入 *out_missing_observations，并使返回值为 false——
        /// 缺观察不等于通过，调用方应报 UNKNOWN 而非 PASS。
        static bool CompareTwoPhaseVisibleToRejected(
            const hgl::ValueArray<CullDiagnosticIdentity> &baseline_visible,
            const hgl::ValueArray<CullDiagnosticDecision> &decisions,
            hgl::ValueArray<CullDiagnosticIdentity> &out_misculled,
            uint32_t *out_missing_observations = nullptr);

        static bool ValidateFaultInjected(
            CullDiagnosticFault fault,
            bool injector_applied,
            CullDiagnosticFault detected_fault);

        static bool InjectFault(CullDiagnosticFault fault,
                                CullDiagnosticFaultEvidence &evidence);
        static CullDiagnosticFault DetectFault(
            const CullDiagnosticFaultEvidence &evidence);
        static bool IsKnownFault(CullDiagnosticFault fault);
        static bool ValidateClosure(
            uint32_t candidate_count,
            uint32_t passed_count,
            uint32_t rejected_count,
            uint32_t not_evaluated_count);
        static bool CanReportPass(uint32_t candidate_count,
                                  uint32_t passed_count,
                                  uint32_t rejected_count,
                                  uint32_t not_evaluated_count,
                                  uint32_t overflow_count,
                                  uint32_t misculled_count,
                                  bool same_snapshot,
                                  bool identity_coverage_complete);
    };
}
