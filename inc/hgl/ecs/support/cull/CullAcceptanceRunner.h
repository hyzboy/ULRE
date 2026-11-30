#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticComparator.h>
#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    /// D7 零误剔除门禁的三态。**UNKNOWN 绝不等于 PASS**：
    /// 缺基线、缺诊断、溢出或快照不一致时只能报 UNKNOWN。
    enum class CullAcceptanceStatus : uint8_t
    {
        Unknown = 0,
        Pass = 1,
        Fail = 2,
    };

    struct CullAcceptanceInput
    {
        hgl::ValueArray<CullDiagnosticIdentity> baseline_visible;
        hgl::ValueArray<CullDiagnosticDecision> decisions;

        uint32_t candidate_count = 0;
        uint32_t passed_count = 0;
        uint32_t rejected_count = 0;
        uint32_t not_evaluated_count = 0;
        uint32_t overflow_count = 0;

        /// 同帧同世界关联凭据：必须来自引擎真实采集盖章（非客户端帧计数器）。
        /// 缺任一世界标识或两者不一致 ⇒ 无法证明同世界 ⇒ UNKNOWN。
        uint32_t baseline_world_id = 0;
        uint32_t rejected_world_id = 0;
        uint32_t baseline_frame_serial = 0;
        uint32_t rejected_frame_serial = 0;
        bool identity_coverage_complete = false;
    };

    struct CullAcceptanceResult
    {
        CullAcceptanceStatus status = CullAcceptanceStatus::Unknown;
        /// UNKNOWN 的原因（`ok` / `no_baseline_visible` / `no_diagnostic_decisions` /
        /// `overflow` / `world_id_missing` / `world_id_mismatch` /
        /// `frame_serial_missing` / `frame_serial_mismatch` /
        /// `identity_coverage_incomplete` / `count_closure_invalid` /
        /// `missing_observations` / `incomplete_identity_evidence`）。
        const char *reason = "ok";
        uint32_t frame_serial = 0;
        uint32_t candidate_count = 0;
        uint32_t early_rejected_count = 0;
        uint32_t late_rejected_count = 0;
        uint32_t misculled_count = 0;
        uint32_t overflow_count = 0;
        /// Baseline 可见但无任何匹配观测的条目数（缺阶段/截断/不同代际）。
        /// 非零时结果只能是 UNKNOWN，绝不升级为 PASS。
        uint32_t missing_observation_count = 0;
        /// 误剔除样本（最多 kMaxSamples 条，供报告引用）。
        static constexpr uint32_t kMaxSamples = 8;
        hgl::ValueArray<CullDiagnosticIdentity> samples;
    };

    class CullAcceptanceRunner
    {
    public:
        /// 纯函数：不做 I/O、不碰 GPU，便于单测与 MCP 端复算。
        static CullAcceptanceResult Evaluate(const CullAcceptanceInput &input);

        static const char *StatusName(CullAcceptanceStatus status);
    };
}//namespace hgl::ecs
