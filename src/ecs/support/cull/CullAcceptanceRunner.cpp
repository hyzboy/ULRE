#include <hgl/ecs/support/cull/CullAcceptanceRunner.h>

namespace hgl::ecs
{
    namespace
    {
        CullAcceptanceResult MakeUnknown(CullAcceptanceResult result,
                                        const char *reason)
        {
            result.status = CullAcceptanceStatus::Unknown;
            result.reason = reason;
            return result;
        }
    }

    const char *CullAcceptanceRunner::StatusName(
        const CullAcceptanceStatus status)
    {
        switch (status)
        {
        case CullAcceptanceStatus::Pass:    return "PASS";
        case CullAcceptanceStatus::Fail:    return "FAIL";
        case CullAcceptanceStatus::Unknown: break;
        }
        return "UNKNOWN";
    }

    CullAcceptanceResult CullAcceptanceRunner::Evaluate(
        const CullAcceptanceInput &input)
    {
        CullAcceptanceResult result;
        result.frame_serial = input.rejected_frame_serial;
        result.candidate_count = input.candidate_count;
        result.overflow_count = input.overflow_count;

        if (input.baseline_visible.GetCount() == 0)
            return MakeUnknown(result, "no_baseline_visible");
        if (input.decisions.GetCount() == 0)
            return MakeUnknown(result, "no_diagnostic_decisions");
        if (input.overflow_count != 0u)
            return MakeUnknown(result, "overflow");
        // 同世界关联：世界标识必须存在且一致，否则无法证明参考与诊断同世界。
        if (input.baseline_world_id == 0u || input.rejected_world_id == 0u)
            return MakeUnknown(result, "world_id_missing");
        if (input.baseline_world_id != input.rejected_world_id)
            return MakeUnknown(result, "world_id_mismatch");
        // 帧序号必须来自引擎真实盖章（>0）；缺失不得回退为常量冒充同帧。
        if (input.baseline_frame_serial == 0u || input.rejected_frame_serial == 0u)
            return MakeUnknown(result, "frame_serial_missing");
        if (input.rejected_frame_serial != input.baseline_frame_serial)
            return MakeUnknown(result, "frame_serial_mismatch");
        if (!input.identity_coverage_complete)
            return MakeUnknown(result, "identity_coverage_incomplete");
        if (!CullDiagnosticComparator::ValidateClosure(
                input.candidate_count, input.passed_count,
                input.rejected_count, input.not_evaluated_count))
            return MakeUnknown(result, "count_closure_invalid");

        for (int i = 0; i < input.decisions.GetCount(); ++i)
        {
            const CullDiagnosticDecision &decision = input.decisions[i];
            switch (decision.temporal_phase)
            {
            case CullDiagnosticTemporalPhase::Early:
                if (decision.outcome == CullDiagnosticOutcome::Rejected)
                    ++result.early_rejected_count;
                break;
            case CullDiagnosticTemporalPhase::Late:
            case CullDiagnosticTemporalPhase::Final:
                if (decision.outcome == CullDiagnosticOutcome::Rejected)
                    ++result.late_rejected_count;
                break;
            default:
                break;
            }
        }

        hgl::ValueArray<CullDiagnosticIdentity> misculled;
        const bool zero_miscull =
            CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
                input.baseline_visible, input.decisions, misculled,
                &result.missing_observation_count);

        result.misculled_count =
            static_cast<uint32_t>(misculled.GetCount());
        const uint32_t sample_count =
            result.misculled_count < CullAcceptanceResult::kMaxSamples
                ? result.misculled_count
                : CullAcceptanceResult::kMaxSamples;
        for (uint32_t i = 0; i < sample_count; ++i)
            result.samples.Add(misculled[i]);

        // 比较器把「证据完整」与「零误剔除」合成一个 bool；这里必须先看计数：
        // 检出误剔除就是 FAIL（证据不完整不能掩盖已观测到的错误）。
        if (result.misculled_count != 0u)
        {
            result.status = CullAcceptanceStatus::Fail;
            result.reason = "misculled";
            return result;
        }
        // 缺观测≠通过：Baseline 可见但没有任何匹配决策条目时只能 UNKNOWN。
        if (result.missing_observation_count != 0u)
            return MakeUnknown(result, "missing_observations");
        if (!zero_miscull)
            return MakeUnknown(result, "incomplete_identity_evidence");

        result.status = CullAcceptanceStatus::Pass;
        result.reason = "ok";
        return result;
    }
}//namespace hgl::ecs
