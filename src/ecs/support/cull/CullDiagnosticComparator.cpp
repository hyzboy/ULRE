#include <hgl/ecs/support/cull/CullDiagnosticComparator.h>
#include <hgl/graph/ubo/ModelExpansionArena.h>

namespace hgl::ecs
{
    namespace
    {
        bool MatchesRejection(const CullDiagnosticIdentity &visible,
                              const CullDiagnosticIdentity &rejected)
        {
            if (!visible.IsValid()
                || !rejected.IsRejectionSelectorValid()
                || visible.entity_index != rejected.entity_index
                || visible.entity_generation != rejected.entity_generation)
                return false;

            if (visible.template_id != 0u
                && rejected.template_id != 0u
                && visible.template_id != rejected.template_id)
                return false;

            if (rejected.part_row != kCullDiagnosticInvalidRow
                && visible.part_row != rejected.part_row)
                return false;
            if (visible.geometry_id != 1u
                && rejected.geometry_id != 0u
                && visible.geometry_id != rejected.geometry_id)
                return false;
            if (rejected.meshlet_row != kCullDiagnosticInvalidRow
                && visible.meshlet_row != rejected.meshlet_row)
                return false;
            return true;
        }
    }

    bool CullDiagnosticComparator::ParseFaultName(
        const hgl::AnsiString &name,
        uint32_t &out_fault_mask)
    {
        out_fault_mask = 0u;
        if (name == "wrong_z_comparison")
            out_fault_mask = graph::kModelExpansionFlagFaultWrongZComparison;
        else if (name == "shrink_bounds")
            out_fault_mask = graph::kModelExpansionFlagFaultShrinkBounds;
        else if (name == "reverse_cone")
            out_fault_mask = graph::kModelExpansionFlagFaultReverseCone;
        else if (name == "force_hzb_miss")
            out_fault_mask = graph::kModelExpansionFlagFaultForceHZBMiss;
        else if (name == "force_mip0")
            out_fault_mask = graph::kModelExpansionFlagFaultForceMip0;
        else if (name == "wrong_identity")
            out_fault_mask = graph::kModelExpansionFlagFaultWrongIdentity;
        else if (name == "wrong_world_transform")
            out_fault_mask = graph::kModelExpansionFlagFaultWrongWorldTransform;
        else if (name == "none")
            return true;
        else
            return false;
        return true;
    }

    bool CullDiagnosticComparator::ParseFaultList(
        const hgl::AnsiString &list,
        uint32_t &out_fault_mask)
    {
        out_fault_mask = 0u;
        const char *cursor = list.c_str();
        if (!cursor)
            return false;

        while (*cursor != '\0')
        {
            while (*cursor == ',' || *cursor == '|' || *cursor == ' '
                   || *cursor == '\t')
                ++cursor;
            const char *begin = cursor;
            while (*cursor != '\0' && *cursor != ',' && *cursor != '|'
                   && *cursor != ' ' && *cursor != '\t')
                ++cursor;
            if (cursor == begin)
                continue;

            const hgl::AnsiString name(begin, static_cast<int>(cursor - begin));
            uint32_t mask = 0u;
            if (!ParseFaultName(name, mask))
            {
                out_fault_mask = 0u;
                return false;
            }
            out_fault_mask |= mask;
        }

        return ValidateFaultMask(out_fault_mask);
    }

    bool CullDiagnosticComparator::ValidateFaultMask(
        const uint32_t fault_mask)
    {
        const uint32_t known_mask =
            graph::kModelExpansionFlagFaultWrongZComparison
            | graph::kModelExpansionFlagFaultShrinkBounds
            | graph::kModelExpansionFlagFaultReverseCone
            | graph::kModelExpansionFlagFaultForceHZBMiss
            | graph::kModelExpansionFlagFaultForceMip0
            | graph::kModelExpansionFlagFaultWrongIdentity
            | graph::kModelExpansionFlagFaultWrongWorldTransform;
        if ((fault_mask & ~known_mask) != 0u)
            return false;
        return true;
    }

    bool CullDiagnosticComparator::ExtractVisibleIdentitiesFromRefID(
        const uint32_t *raw_rgba32u,
        const uint32_t pixel_count,
        hgl::ValueArray<CullDiagnosticIdentity> &out_visible)
    {
        out_visible.Clear();
        if (!raw_rgba32u)
            return false;

        for (uint32_t i = 0u; i < pixel_count; ++i)
        {
            const uint32_t *pixel = raw_rgba32u + i * 4u;
            if (pixel[0] == 0u
                && pixel[1] == 0u
                && pixel[2] == 0u
                && pixel[3] == 0u)
                continue;

            CullDiagnosticIdentity identity;
            identity.entity_index = pixel[0];
            identity.entity_generation = pixel[1];
            identity.template_id = 0u;
            identity.part_row = pixel[2];
            identity.meshlet_row = pixel[3];
            identity.geometry_id = 1u; // reference-layout sentinel: geometry unknown

            if (!identity.IsValid())
                return false;

            bool duplicate = false;
            for (int j = 0; j < out_visible.GetCount(); ++j)
            {
                if (out_visible[j] == identity)
                {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate)
                out_visible.Add(identity);
        }
        return true;
    }

    bool CullDiagnosticComparator::CompareVisibleToRejected(
        const hgl::ValueArray<CullDiagnosticIdentity> &baseline_visible,
        const hgl::ValueArray<CullDiagnosticIdentity> &rejected,
        hgl::ValueArray<CullDiagnosticIdentity> &out_misculled)
    {
        out_misculled.Clear();
        bool evidence_complete = true;

        for (int b = 0; b < baseline_visible.GetCount(); ++b)
        {
            const CullDiagnosticIdentity &visible = baseline_visible[b];
            if (!visible.IsValid())
            {
                evidence_complete = false;
                continue;
            }

            bool misculled = false;
            for (int r = 0; r < rejected.GetCount(); ++r)
            {
                const CullDiagnosticIdentity &rejected_identity = rejected[r];
                if (!rejected_identity.IsRejectionSelectorValid())
                {
                    evidence_complete = false;
                    continue;
                }

                if (MatchesRejection(visible, rejected_identity))
                {
                    misculled = true;
                    break;
                }
            }

            if (misculled)
                out_misculled.Add(visible);
        }

        return evidence_complete && out_misculled.GetCount() == 0;
    }

    bool CullDiagnosticComparator::CompareTwoPhaseVisibleToRejected(
        const hgl::ValueArray<CullDiagnosticIdentity> &baseline_visible,
        const hgl::ValueArray<CullDiagnosticDecision> &decisions,
        hgl::ValueArray<CullDiagnosticIdentity> &out_misculled,
        uint32_t *out_missing_observations)
    {
        out_misculled.Clear();
        uint32_t missing = 0u;
        if (out_missing_observations)
            *out_missing_observations = 0u;
        if (baseline_visible.GetCount() == 0)
            return true;
        if (decisions.GetCount() == 0)
        {
            // 全部 Baseline 观测缺失：证据不足，不得宣称零误剔除。
            missing = static_cast<uint32_t>(baseline_visible.GetCount());
            if (out_missing_observations)
                *out_missing_observations = missing;
            return false;
        }

        struct PhaseAggregate
        {
            CullDiagnosticIdentity identity;
            bool early_rejected = false;
            bool late_rejected = false;
            bool single_rejected = false;
            bool accepted = false;
            int next = -1;
        };

        bool evidence_complete = true;
        uint32_t max_entity_index = 0u;

        for (int i = 0; i < decisions.GetCount(); ++i)
        {
            const CullDiagnosticDecision &decision = decisions[i];
            if (!decision.identity.IsRejectionSelectorValid())
            {
                evidence_complete = false;
                continue;
            }
            const uint32_t entity_index = decision.identity.entity_index;
            if (entity_index == kCullDiagnosticInvalidRow)
            {
                evidence_complete = false;
                continue;
            }
            if (entity_index > max_entity_index)
                max_entity_index = entity_index;
        }

        hgl::ValueArray<PhaseAggregate> aggregates;
        hgl::ValueArray<int> entity_head;
        if (!entity_head.Resize(static_cast<int>(max_entity_index + 1u)))
            return false;
        for (int i = 0; i < entity_head.GetCount(); ++i)
            entity_head[i] = -1;

        for (int i = 0; i < decisions.GetCount(); ++i)
        {
            const CullDiagnosticDecision &decision = decisions[i];
            if (!decision.identity.IsRejectionSelectorValid())
                continue;

            int aggregate_index = -1;
            for (int cursor = entity_head[decision.identity.entity_index];
                 cursor >= 0;
                 cursor = aggregates[cursor].next)
            {
                const CullDiagnosticIdentity &existing =
                    aggregates[cursor].identity;
                if (existing.entity_index == decision.identity.entity_index
                    && existing.entity_generation
                        == decision.identity.entity_generation
                    && existing.template_id == decision.identity.template_id
                    && existing.part_row == decision.identity.part_row
                    && existing.meshlet_row == decision.identity.meshlet_row
                    && existing.geometry_id == decision.identity.geometry_id)
                {
                    aggregate_index = cursor;
                    break;
                }
            }

            if (aggregate_index < 0)
            {
                PhaseAggregate aggregate;
                aggregate.identity = decision.identity;
                aggregate_index = aggregates.Add(aggregate);
                aggregates[aggregate_index].next =
                    entity_head[decision.identity.entity_index];
                entity_head[decision.identity.entity_index] = aggregate_index;
            }

            PhaseAggregate &aggregate = aggregates[aggregate_index];
            // 只有明确 Passed 才是可信接受；NotEvaluated/Invalid/Bypassed 既非
            // 接受也非拒绝，不能据此闭合判定（缺观测 ⇒ UNKNOWN，不得伪通过）。
            const bool accepted_outcome =
                decision.outcome == CullDiagnosticOutcome::Passed;
            const bool rejected_outcome =
                decision.outcome == CullDiagnosticOutcome::Rejected;
            if (decision.temporal_phase == CullDiagnosticTemporalPhase::Early)
            {
                if (rejected_outcome)
                    aggregate.early_rejected = true;
                else if (accepted_outcome)
                    aggregate.accepted = true;
            }
            else if (decision.temporal_phase == CullDiagnosticTemporalPhase::Late
                     || decision.temporal_phase == CullDiagnosticTemporalPhase::Final)
            {
                if (rejected_outcome)
                    aggregate.late_rejected = true;
                else if (accepted_outcome)
                    aggregate.accepted = true;
            }
            else
            {
                if (rejected_outcome)
                    aggregate.single_rejected = true;
                else if (accepted_outcome)
                    aggregate.accepted = true;
            }
        }

        for (int b = 0; b < baseline_visible.GetCount(); ++b)
        {
            const CullDiagnosticIdentity &visible = baseline_visible[b];
            if (!visible.IsValid())
            {
                evidence_complete = false;
                continue;
            }
            if (visible.entity_index == kCullDiagnosticInvalidRow)
                continue;
            if (visible.entity_index > max_entity_index)
            {
                // 该实体没有任何决策记录：缺观测，按 UNKNOWN 处理。
                ++missing;
                continue;
            }

            const PhaseAggregate *match = nullptr;
            for (int cursor = entity_head[visible.entity_index];
                 cursor >= 0;
                 cursor = aggregates[cursor].next)
            {
                if (MatchesRejection(visible, aggregates[cursor].identity))
                {
                    match = &aggregates[cursor];
                    break;
                }
            }
            if (!match)
            {
                // 有同实体记录但身份/代际不匹配 ⇒ 本身份未被观测。
                ++missing;
                continue;
            }

            // 阶段观测真值表（缺必需阶段不得伪通过）：
            //  - 任一可信接受（同帧同身份）⇒ 该身份无误剔；不据此填补其他身份缺失。
            //  - Early+Late 双拒绝且覆盖完整，或单阶段合同明确拒绝 ⇒ 误剔 FAIL。
            //  - 仅一个两阶段拒绝缺另一阶段，或无任何可信接受/拒绝 ⇒ 缺观测 UNKNOWN。
            if (match->accepted)
                continue;
            if (match->early_rejected && match->late_rejected)
            {
                out_misculled.Add(visible);   // 双拒绝：Late 未补画
                continue;
            }
            if (match->single_rejected)
            {
                out_misculled.Add(visible);   // 单阶段合同明确拒绝
                continue;
            }
            ++missing;   // 仅早/仅晚拒绝缺另一阶段，或完全无可信观测
        }

        if (out_missing_observations)
            *out_missing_observations = missing;
        return evidence_complete && missing == 0u
            && out_misculled.GetCount() == 0;
    }

    bool CullDiagnosticComparator::ValidateFaultInjected(
        CullDiagnosticFault fault,
        bool injector_applied,
        CullDiagnosticFault detected_fault)
    {
        if (!IsKnownFault(fault))
            return false;
        return injector_applied && detected_fault == fault;
    }

    bool CullDiagnosticComparator::InjectFault(
        CullDiagnosticFault fault,
        CullDiagnosticFaultEvidence &evidence)
    {
        switch (fault)
        {
        case CullDiagnosticFault::ZeroHZB:
            evidence.zero_hzb = true;
            return true;
        case CullDiagnosticFault::StaleHZB:
            evidence.stale_hzb = true;
            return true;
        case CullDiagnosticFault::WrongZComparison:
            evidence.wrong_z_comparison = true;
            return true;
        case CullDiagnosticFault::MissingOddMipEdge:
            evidence.missing_odd_mip_edge = true;
            return true;
        case CullDiagnosticFault::WrongWorldTransform:
            evidence.wrong_world_transform = true;
            return true;
        case CullDiagnosticFault::WrongIdentityMapping:
            evidence.wrong_identity_mapping = true;
            return true;
        case CullDiagnosticFault::None:
            return false;
        }

        return false;
    }

    CullDiagnosticFault CullDiagnosticComparator::DetectFault(
        const CullDiagnosticFaultEvidence &evidence)
    {
        if (evidence.zero_hzb)
            return CullDiagnosticFault::ZeroHZB;
        if (evidence.stale_hzb)
            return CullDiagnosticFault::StaleHZB;
        if (evidence.wrong_z_comparison)
            return CullDiagnosticFault::WrongZComparison;
        if (evidence.missing_odd_mip_edge)
            return CullDiagnosticFault::MissingOddMipEdge;
        if (evidence.wrong_world_transform)
            return CullDiagnosticFault::WrongWorldTransform;
        if (evidence.wrong_identity_mapping)
            return CullDiagnosticFault::WrongIdentityMapping;
        return CullDiagnosticFault::None;
    }

    bool CullDiagnosticComparator::IsKnownFault(
        CullDiagnosticFault fault)
    {
        switch (fault)
        {
        case CullDiagnosticFault::None:
            return false;
        case CullDiagnosticFault::ZeroHZB:
        case CullDiagnosticFault::StaleHZB:
        case CullDiagnosticFault::WrongZComparison:
        case CullDiagnosticFault::MissingOddMipEdge:
        case CullDiagnosticFault::WrongWorldTransform:
        case CullDiagnosticFault::WrongIdentityMapping:
            return true;
        }

        return false;
    }

    bool CullDiagnosticComparator::CanReportPass(
        uint32_t candidate_count,
        uint32_t passed_count,
        uint32_t rejected_count,
        uint32_t not_evaluated_count,
        uint32_t overflow_count,
        uint32_t misculled_count,
        bool same_snapshot,
        bool identity_coverage_complete)
    {
        return same_snapshot
            && identity_coverage_complete
            && overflow_count == 0u
            && misculled_count == 0u
            && ValidateClosure(candidate_count, passed_count,
                               rejected_count, not_evaluated_count);
    }

    bool CullDiagnosticComparator::ValidateClosure(
        uint32_t candidate_count,
        uint32_t passed_count,
        uint32_t rejected_count,
        uint32_t not_evaluated_count)
    {
        if (candidate_count != passed_count + rejected_count + not_evaluated_count)
            return false;
        return true;
    }
}
