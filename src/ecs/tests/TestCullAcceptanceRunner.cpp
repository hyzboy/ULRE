#include <hgl/ecs/support/cull/CullAcceptanceRunner.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    CullDiagnosticIdentity MakeIdentity(uint32_t entity, uint32_t meshlet)
    {
        CullDiagnosticIdentity identity;
        identity.entity_index = entity;
        identity.entity_generation = 1u;
        identity.template_id = 1u;
        identity.part_row = 3u;
        identity.meshlet_row = meshlet;
        identity.instance_row = 1u;
        identity.bucket_slot = 2u;
        identity.geometry_id = 20u;
        return identity;
    }

    CullDiagnosticDecision MakeDecision(const CullDiagnosticIdentity &identity,
                                        CullDiagnosticTemporalPhase phase,
                                        CullDiagnosticOutcome outcome)
    {
        CullDiagnosticDecision decision;
        decision.identity = identity;
        decision.temporal_phase = phase;
        decision.outcome = outcome;
        return decision;
    }

    CullAcceptanceInput MakeInput()
    {
        CullAcceptanceInput input;
        input.baseline_visible.Add(MakeIdentity(1u, 12u));
        input.candidate_count = 2u;
        input.passed_count = 0u;
        input.rejected_count = 2u;
        input.not_evaluated_count = 0u;
        input.overflow_count = 0u;
        input.baseline_world_id = 1u;
        input.rejected_world_id = 1u;
        input.baseline_frame_serial = 42u;
        input.rejected_frame_serial = 42u;
        input.identity_coverage_complete = true;
        return input;
    }
}

int main()
{
    const CullDiagnosticIdentity visible = MakeIdentity(1u, 12u);

    // 1. Early+Late 双拒绝 ⇒ FAIL，并带样本。
    {
        CullAcceptanceInput input = MakeInput();
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Rejected));
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Late,
            CullDiagnosticOutcome::Rejected));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Fail
            || result.misculled_count != 1u
            || result.early_rejected_count != 1u
            || result.late_rejected_count != 1u
            || result.samples.GetCount() != 1u)
        {
            GLogError(u8"acceptance: double reject should FAIL");
            return 1;
        }
    }

    // 2. Early 拒绝 + Late 补画 ⇒ PASS，且各相位计数独立。
    {
        CullAcceptanceInput input = MakeInput();
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Rejected));
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Late,
            CullDiagnosticOutcome::Passed));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Pass
            || result.misculled_count != 0u
            || result.missing_observation_count != 0u
            || result.early_rejected_count != 1u
            || result.late_rejected_count != 0u)
        {
            GLogError(u8"acceptance: Early reject recovered by Late should PASS");
            return 2;
        }
    }

    // 3. 溢出 ⇒ UNKNOWN，绝不 PASS。
    {
        CullAcceptanceInput input = MakeInput();
        input.overflow_count = 3u;
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Passed));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Unknown
            || result.reason == nullptr)
        {
            GLogError(u8"acceptance: overflow must be UNKNOWN");
            return 3;
        }
    }

    // 4. 缺基线 / 缺诊断 / 帧号不一致 / 闭环不成立 ⇒ UNKNOWN。
    {
        CullAcceptanceInput no_baseline = MakeInput();
        no_baseline.baseline_visible.Clear();
        no_baseline.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Passed));

        CullAcceptanceInput no_decisions = MakeInput();

        CullAcceptanceInput frame_mismatch = MakeInput();
        frame_mismatch.rejected_frame_serial = 43u;
        frame_mismatch.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Passed));

        CullAcceptanceInput closure_invalid = MakeInput();
        closure_invalid.candidate_count = 5u;

        if (CullAcceptanceRunner::Evaluate(no_baseline).status
                != CullAcceptanceStatus::Unknown
            || CullAcceptanceRunner::Evaluate(no_decisions).status
                != CullAcceptanceStatus::Unknown
            || CullAcceptanceRunner::Evaluate(frame_mismatch).status
                != CullAcceptanceStatus::Unknown
            || CullAcceptanceRunner::Evaluate(closure_invalid).status
                != CullAcceptanceStatus::Unknown)
        {
            GLogError(u8"acceptance: missing evidence must be UNKNOWN");
            return 4;
        }
    }

    // 5. 单阶段拒绝 ⇒ 仍按旧口径 FAIL。
    {
        CullAcceptanceInput input = MakeInput();
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Reference,
            CullDiagnosticOutcome::Rejected));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Fail
            || result.misculled_count != 1u)
        {
            GLogError(u8"acceptance: single-phase reject should FAIL");
            return 5;
        }
    }

    // 6. 状态名稳定（MCP 契约按字符串对齐）。
    if (!(AnsiString(CullAcceptanceRunner::StatusName(
              CullAcceptanceStatus::Pass)) == "PASS")
        || !(AnsiString(CullAcceptanceRunner::StatusName(
                 CullAcceptanceStatus::Fail)) == "FAIL")
        || !(AnsiString(CullAcceptanceRunner::StatusName(
                 CullAcceptanceStatus::Unknown)) == "UNKNOWN"))
    {
        GLogError(u8"acceptance: status names drifted");
        return 6;
    }

    // 7. D2 口径：Baseline 可见但无匹配观测 ⇒ UNKNOWN "missing_observations"，绝不 PASS。
    {
        CullAcceptanceInput input = MakeInput();
        input.baseline_visible.Add(MakeIdentity(2u, 44u));
        input.candidate_count = 2u;
        input.passed_count = 1u;
        input.rejected_count = 0u;
        input.not_evaluated_count = 1u;
        input.decisions.Add(MakeDecision(
            MakeIdentity(1u, 12u), CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Passed));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Unknown
            || result.missing_observation_count != 1u
            || !(AnsiString(result.reason) == "missing_observations"))
        {
            GLogError(u8"acceptance: missing observations must be UNKNOWN");
            return 7;
        }
    }

    // 8（第2项）：两阶段上下文仅 Early 拒绝、缺 Late ⇒ UNKNOWN，绝不 PASS。
    {
        CullAcceptanceInput input = MakeInput();
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Rejected));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Unknown
            || result.misculled_count != 0u
            || result.missing_observation_count != 1u
            || !(AnsiString(result.reason) == "missing_observations"))
        {
            GLogError(u8"acceptance: Early-only reject must be UNKNOWN");
            return 8;
        }
    }

    // 9（第2项）：仅 Late 拒绝、缺 Early ⇒ UNKNOWN。
    {
        CullAcceptanceInput input = MakeInput();
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Late,
            CullDiagnosticOutcome::Rejected));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Unknown
            || result.missing_observation_count != 1u)
        {
            GLogError(u8"acceptance: Late-only reject must be UNKNOWN");
            return 9;
        }
    }

    // 10（第2项）：NotEvaluated 非可信接受 ⇒ UNKNOWN。
    {
        CullAcceptanceInput input = MakeInput();
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::NotEvaluated));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Unknown
            || result.missing_observation_count != 1u)
        {
            GLogError(u8"acceptance: NotEvaluated must be UNKNOWN");
            return 10;
        }
    }

    // 11（第2项）：已证实误剔与缺观测并存 ⇒ 优先 FAIL，且缺观测计数保留。
    {
        CullAcceptanceInput input = MakeInput();
        input.baseline_visible.Add(MakeIdentity(2u, 44u));
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Rejected));
        input.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Late,
            CullDiagnosticOutcome::Rejected));
        const CullAcceptanceResult result = CullAcceptanceRunner::Evaluate(input);
        if (result.status != CullAcceptanceStatus::Fail
            || result.misculled_count != 1u
            || result.missing_observation_count != 1u)
        {
            GLogError(u8"acceptance: misculled must outrank missing, keep both");
            return 11;
        }
    }

    // 12（第10项）：同世界同帧关联凭据缺失/不一致 ⇒ UNKNOWN，绝不 PASS。
    {
        CullAcceptanceInput world_missing = MakeInput();
        world_missing.baseline_world_id = 0u;
        world_missing.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Passed));

        CullAcceptanceInput world_mismatch = MakeInput();
        world_mismatch.rejected_world_id = 2u;
        world_mismatch.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Passed));

        CullAcceptanceInput frame_missing = MakeInput();
        frame_missing.baseline_frame_serial = 0u;
        frame_missing.decisions.Add(MakeDecision(
            visible, CullDiagnosticTemporalPhase::Early,
            CullDiagnosticOutcome::Passed));

        const CullAcceptanceResult wm = CullAcceptanceRunner::Evaluate(world_missing);
        const CullAcceptanceResult wx = CullAcceptanceRunner::Evaluate(world_mismatch);
        const CullAcceptanceResult fm = CullAcceptanceRunner::Evaluate(frame_missing);
        if (wm.status != CullAcceptanceStatus::Unknown
            || !(AnsiString(wm.reason) == "world_id_missing")
            || wx.status != CullAcceptanceStatus::Unknown
            || !(AnsiString(wx.reason) == "world_id_mismatch")
            || fm.status != CullAcceptanceStatus::Unknown
            || !(AnsiString(fm.reason) == "frame_serial_missing"))
        {
            GLogError(u8"acceptance: correlation credential must gate UNKNOWN");
            return 12;
        }
    }

    return 0;
}
