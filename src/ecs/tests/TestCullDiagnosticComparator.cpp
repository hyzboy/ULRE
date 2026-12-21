#include <hgl/ecs/support/cull/CullDiagnosticComparator.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include <hgl/log/Log.h>
#include <hgl/type/ValueArray.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    uint32_t parsed_mask = 0u;
    if (!CullDiagnosticComparator::ParseFaultName(
            hgl::AnsiString("wrong_z_comparison"), parsed_mask)
        || parsed_mask
            != hgl::scene::kModelExpansionFlagFaultWrongZComparison
        || !CullDiagnosticComparator::ValidateFaultMask(parsed_mask)
        || CullDiagnosticComparator::ParseFaultName(
            hgl::AnsiString("unknown_fault"), parsed_mask))
    {
        GLogError(u8"Cull diagnostic fault-name mask parsing failed");
        return 11;
    }
    if (!CullDiagnosticComparator::ParseFaultName(
            hgl::AnsiString("wrong_world_transform"), parsed_mask)
        || parsed_mask
            != hgl::scene::kModelExpansionFlagFaultWrongWorldTransform
        || !CullDiagnosticComparator::ParseFaultName(
            hgl::AnsiString("wrong_identity"), parsed_mask)
        || parsed_mask
            != hgl::scene::kModelExpansionFlagFaultWrongIdentity)
    {
        GLogError(u8"Cull diagnostic transform/identity fault parsing failed");
        return 12;
    }

    uint32_t list_mask = 0u;
    if (!CullDiagnosticComparator::ParseFaultList(
            hgl::AnsiString(" wrong_z_comparison , force_mip0 "), list_mask)
        || list_mask
            != (hgl::scene::kModelExpansionFlagFaultWrongZComparison
                | hgl::scene::kModelExpansionFlagFaultForceMip0))
    {
        GLogError(u8"Cull diagnostic fault list parsing failed");
        return 13;
    }
    if (!CullDiagnosticComparator::ParseFaultList(
            hgl::AnsiString("shrink_bounds|wrong_identity"), list_mask)
        || list_mask
            != (hgl::scene::kModelExpansionFlagFaultShrinkBounds
                | hgl::scene::kModelExpansionFlagFaultWrongIdentity)
        || !CullDiagnosticComparator::ParseFaultList(
            hgl::AnsiString("none"), list_mask)
        || list_mask != 0u)
    {
        GLogError(u8"Cull diagnostic fault list alternatives failed");
        return 14;
    }
    if (CullDiagnosticComparator::ParseFaultList(
            hgl::AnsiString("wrong_z_comparison,bogus_fault"), list_mask)
        || list_mask != 0u)
    {
        GLogError(u8"Cull diagnostic fault list accepted an unknown name");
        return 15;
    }

    const uint32_t reference_pixels[]{
        1u, 1u, 3u, 12u,
        1u, 1u, 3u, 12u,
        2u, 1u, 4u, 13u,
        0u, 0u, 0u, 0u
    };
    ValueArray<CullDiagnosticIdentity> reference_visible;
    if (!CullDiagnosticComparator::ExtractVisibleIdentitiesFromRefID(
            reference_pixels, 4u, reference_visible)
        || reference_visible.GetCount() != 2
        || reference_visible[0].entity_index != 1u
        || reference_visible[0].entity_generation != 1u
        || reference_visible[0].part_row != 3u
        || reference_visible[0].meshlet_row != 12u
        || reference_visible[1].entity_index != 2u)
    {
        GLogError(u8"Cull diagnostic reference-ID pixel extraction failed");
        return 9;
    }

    CullDiagnosticIdentity visible_a{
        1u, 1u, 1u, 3u, 12u, 1u, 2u, 20u
    };
    CullDiagnosticIdentity visible_b{
        2u, 1u, 1u, 4u, 13u, 1u, 2u, 20u
    };
    CullDiagnosticIdentity visible_a_meshlet2 = visible_a;
    visible_a_meshlet2.meshlet_row = 13u;
    CullDiagnosticIdentity rejected{
        1u, 1u, 1u, 3u, 12u, 1u, 2u, 20u
    };
    rejected.instance_row = 99u;
    rejected.bucket_slot = 101u;

    ValueArray<CullDiagnosticIdentity> baseline;
    baseline.Add(visible_a);
    baseline.Add(visible_a_meshlet2);
    baseline.Add(visible_b);
    ValueArray<CullDiagnosticIdentity> reject;
    reject.Add(rejected);
    ValueArray<CullDiagnosticIdentity> misculled;

    if (CullDiagnosticComparator::CompareVisibleToRejected(
            baseline, reject, misculled)
        || misculled.GetCount() != 1
        || misculled[0] != visible_a)
    {
        GLogError(u8"Cull diagnostic mis-cull comparator failed");
        return 1;
    }

    CullDiagnosticIdentity rejected_part = rejected;
    rejected_part.meshlet_row = kCullDiagnosticInvalidRow;
    reject.Clear();
    reject.Add(rejected_part);
    misculled.Clear();
    if (CullDiagnosticComparator::CompareVisibleToRejected(
            baseline, reject, misculled)
        || misculled.GetCount() != 2)
    {
        GLogError(u8"Cull diagnostic Part-level rejection did not match all Meshlets");
        return 2;
    }

    CullDiagnosticIdentity rejected_entity = rejected;
    rejected_entity.part_row = kCullDiagnosticInvalidRow;
    rejected_entity.meshlet_row = kCullDiagnosticInvalidRow;
    rejected_entity.geometry_id = 0u;
    reject.Clear();
    reject.Add(rejected_entity);
    misculled.Clear();
    if (CullDiagnosticComparator::CompareVisibleToRejected(
            baseline, reject, misculled)
        || misculled.GetCount() != 2)
    {
        GLogError(u8"Cull diagnostic Entity-level rejection did not match Parts");
        return 3;
    }

    CullDiagnosticIdentity invalid_rejection = rejected;
    invalid_rejection.entity_generation = 0u;
    ValueArray<CullDiagnosticIdentity> zero_generation_baseline;
    CullDiagnosticIdentity zero_visible = visible_a;
    zero_visible.entity_generation = 0u;
    zero_generation_baseline.Add(zero_visible);
    reject.Clear();
    reject.Add(invalid_rejection);
    misculled.Clear();
    if (CullDiagnosticComparator::CompareVisibleToRejected(
            zero_generation_baseline, reject, misculled)
        || misculled.GetCount() != 1)
    {
        GLogError(u8"Cull diagnostic zero-generation snapshot mismatch count=%d",
                  misculled.GetCount());
        return 4;
    }

    invalid_rejection.geometry_id = 0u;
    reject.Clear();
    reject.Add(invalid_rejection);
    misculled.Clear();
    if (CullDiagnosticComparator::CompareVisibleToRejected(
            zero_generation_baseline, reject, misculled)
        || misculled.GetCount() != 0)
    {
        GLogError(u8"Cull diagnostic invalid rejection evidence was accepted");
        return 4;
    }

    ValueArray<CullDiagnosticIdentity> safe_reject;
    CullDiagnosticIdentity not_visible{
        9u, 1u, 1u, 8u, 80u, 1u, 2u, 20u
    };
    safe_reject.Add(not_visible);
    misculled.Clear();
    if (!CullDiagnosticComparator::CompareVisibleToRejected(
            baseline, safe_reject, misculled)
        || misculled.GetCount() != 0)
    {
        GLogError(u8"Cull diagnostic valid rejection comparator failed");
        return 5;
    }

    ValueArray<CullDiagnosticDecision> union_decisions;
    ValueArray<CullDiagnosticIdentity> union_misculled;

    auto add_union_decision = [&](const CullDiagnosticIdentity &identity,
                                  CullDiagnosticTemporalPhase phase,
                                  CullDiagnosticOutcome outcome)
    {
        CullDiagnosticDecision decision;
        decision.identity = identity;
        decision.temporal_phase = phase;
        decision.outcome = outcome;
        union_decisions.Add(decision);
    };

    // D2 口径：Baseline 里每个可见身份都必须有观测，否则缺观测按 UNKNOWN。
    // 覆盖用例主体 visible_a 之外的两个基线条目（Early 通过即可）。
    uint32_t missing_obs = 0u;
    auto cover_others = [&]()
    {
        add_union_decision(visible_b, CullDiagnosticTemporalPhase::Early,
                           CullDiagnosticOutcome::Passed);
        add_union_decision(visible_a_meshlet2, CullDiagnosticTemporalPhase::Early,
                           CullDiagnosticOutcome::Passed);
    };

    // A：Early 拒绝 + Late 补画 ⇒ 联合接受，0 误剔除。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Late,
                       CullDiagnosticOutcome::Passed);
    cover_others();
    union_misculled.Clear();
    if (!CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 0
        || missing_obs != 0u)
    {
        GLogError(u8"Two-phase union accepted Early-rejected/Late-passed item");
        return 20;
    }

    // B：Early 通过、Late 未评估 ⇒ 0 误剔除。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Passed);
    cover_others();
    union_misculled.Clear();
    if (!CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 0
        || missing_obs != 0u)
    {
        GLogError(u8"Two-phase union accepted Early-passed item");
        return 21;
    }

    // C：Early + Late 双拒绝且 Baseline 可见 ⇒ 真误剔除（非缺观测）。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Late,
                       CullDiagnosticOutcome::Rejected);
    cover_others();
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 1
        || union_misculled[0] != visible_a
        || missing_obs != 0u)
    {
        GLogError(u8"Two-phase union missed Early+Late rejection");
        return 22;
    }

    // D：仅 Late 拒绝（Early 已通过）⇒ 不属于误剔除。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Passed);
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Late,
                       CullDiagnosticOutcome::Rejected);
    cover_others();
    union_misculled.Clear();
    if (!CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 0
        || missing_obs != 0u)
    {
        GLogError(u8"Two-phase union accepted Late-only rejection");
        return 23;
    }

    // E：单阶段 Reference 拒绝 ⇒ 仍按旧口径检出。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Reference,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_b, CullDiagnosticTemporalPhase::Reference,
                       CullDiagnosticOutcome::Passed);
    add_union_decision(visible_a_meshlet2, CullDiagnosticTemporalPhase::Reference,
                       CullDiagnosticOutcome::Passed);
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 1
        || missing_obs != 0u)
    {
        GLogError(u8"Single-phase union rejected item was not misculled");
        return 24;
    }

    // F：无决策证据 ⇒ 不得宣称零误剔除，全部 Baseline 计为缺观测。
    union_decisions.Clear();
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 0
        || missing_obs != static_cast<uint32_t>(baseline.GetCount()))
    {
        GLogError(u8"Two-phase union accepted empty decision evidence");
        return 25;
    }

    // G（D2 反例）：只覆盖 visible_a ⇒ false 且缺观测=2，缺观察≠通过。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Passed);
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || missing_obs != 2u)
    {
        GLogError(u8"Two-phase union treated missing observations as pass");
        return 30;
    }

    // H（D2 反例）：同下标但不同代际的决策不算观测 ⇒ false + 缺观测=1。
    {
        CullDiagnosticIdentity stale_gen = visible_a;
        stale_gen.entity_generation = 7u;
        union_decisions.Clear();
        add_union_decision(stale_gen, CullDiagnosticTemporalPhase::Early,
                           CullDiagnosticOutcome::Passed);
        add_union_decision(visible_b, CullDiagnosticTemporalPhase::Early,
                           CullDiagnosticOutcome::Passed);
        add_union_decision(visible_a_meshlet2,
                           CullDiagnosticTemporalPhase::Early,
                           CullDiagnosticOutcome::Passed);
        union_misculled.Clear();
        if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
                baseline, union_decisions, union_misculled, &missing_obs)
            || missing_obs != 1u)
        {
            GLogError(u8"Two-phase union matched a stale generation");
            return 31;
        }
    }

    // I（D2 反例）：同一身份重复双拒绝 ⇒ 聚合去重，误剔除计数为 1 而非 2。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Late,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Late,
                       CullDiagnosticOutcome::Rejected);
    cover_others();
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 1
        || missing_obs != 0u)
    {
        GLogError(u8"Two-phase union double-counted duplicate rejects");
        return 32;
    }

    // J（第2项反例）：两阶段上下文里仅 Early 拒绝、缺 Late ⇒ 缺观测 UNKNOWN，
    // 不得落入默认 misculled=false 而伪通过。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Rejected);
    cover_others();
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 0
        || missing_obs != 1u)
    {
        GLogError(u8"Two-phase Early-only reject was silently passed");
        return 33;
    }

    // K（第2项反例）：仅 Late 拒绝、缺 Early ⇒ 缺观测 UNKNOWN。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Late,
                       CullDiagnosticOutcome::Rejected);
    cover_others();
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 0
        || missing_obs != 1u)
    {
        GLogError(u8"Two-phase Late-only reject was silently passed");
        return 34;
    }

    // L（第2项反例）：NotEvaluated 不是可信接受 ⇒ 缺观测，不得当通过。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::NotEvaluated);
    cover_others();
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 0
        || missing_obs != 1u)
    {
        GLogError(u8"Two-phase NotEvaluated outcome was treated as accept");
        return 35;
    }

    // M（第2项）：已证实误剔（visible_a 双拒绝）与缺观测（visible_b 无记录）
    // 并存 ⇒ 返回 false，误剔=1 且缺观测=1 同时保留（runner 据此优先 FAIL）。
    union_decisions.Clear();
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_a, CullDiagnosticTemporalPhase::Late,
                       CullDiagnosticOutcome::Rejected);
    add_union_decision(visible_a_meshlet2, CullDiagnosticTemporalPhase::Early,
                       CullDiagnosticOutcome::Passed);
    union_misculled.Clear();
    if (CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
            baseline, union_decisions, union_misculled, &missing_obs)
        || union_misculled.GetCount() != 1
        || union_misculled[0] != visible_a
        || missing_obs != 1u)
    {
        GLogError(u8"Two-phase mixed misculled+missing lost a count");
        return 36;
    }

    const CullDiagnosticFault faults[] = {
        CullDiagnosticFault::ZeroHZB,
        CullDiagnosticFault::StaleHZB,
        CullDiagnosticFault::WrongZComparison,
        CullDiagnosticFault::MissingOddMipEdge,
        CullDiagnosticFault::WrongWorldTransform,
        CullDiagnosticFault::WrongIdentityMapping
    };
    for (uint32_t i = 0u;
         i < static_cast<uint32_t>(6u);
         ++i)
    {
        CullDiagnosticFaultEvidence evidence;
        const bool injected =
            CullDiagnosticComparator::InjectFault(faults[i], evidence);
        const CullDiagnosticFault detected =
            CullDiagnosticComparator::DetectFault(evidence);
        if (!CullDiagnosticComparator::ValidateFaultInjected(
                faults[i], injected, detected))
        {
            GLogError(u8"Cull diagnostic fault evidence classification failed: %u", i);
            return 6;
        }
        if (CullDiagnosticComparator::ValidateFaultInjected(
                faults[i], injected, CullDiagnosticFault::None))
        {
            GLogError(u8"Cull diagnostic undetected fault accepted: %u", i);
            return 7;
        }

        reject.Clear();
        rejected.meshlet_row = kCullDiagnosticInvalidRow;
        rejected.part_row = kCullDiagnosticInvalidRow;
        reject.Add(rejected);
        misculled.Clear();
        if (CullDiagnosticComparator::CompareVisibleToRejected(
                baseline, reject, misculled)
            || misculled.GetCount() == 0)
        {
            GLogError(u8"Cull diagnostic fault case produced no detected mis-cull: %u", i);
            return 10;
        }
    }

    if (!CullDiagnosticComparator::ValidateClosure(100u, 70u, 20u, 10u)
        || CullDiagnosticComparator::ValidateClosure(100u, 70u, 20u, 11u)
        || !CullDiagnosticComparator::CanReportPass(
            100u, 70u, 20u, 10u, 0u, 0u, true, true)
        || CullDiagnosticComparator::CanReportPass(
            100u, 70u, 20u, 10u, 1u, 0u, true, true)
        || CullDiagnosticComparator::CanReportPass(
            100u, 70u, 20u, 10u, 0u, 1u, true, true)
        || CullDiagnosticComparator::CanReportPass(
            100u, 70u, 20u, 10u, 0u, 0u, false, true)
        || CullDiagnosticComparator::CanReportPass(
            100u, 70u, 20u, 10u, 0u, 0u, true, false))
    {
        GLogError(u8"Cull diagnostic closure validation failed");
        return 8;
    }

    GLogInfo(u8"TestCullDiagnosticComparator: all checks passed");
    return 0;
}
