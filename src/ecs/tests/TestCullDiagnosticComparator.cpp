#include <hgl/ecs/support/cull/CullDiagnosticComparator.h>
#include <hgl/graph/ubo/ModelExpansionArena.h>
#include <hgl/log/Log.h>
#include <hgl/type/ValueArray.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    uint32_t parsed_mask = 0u;
    if (!CullDiagnosticComparator::ParseFaultName(
            hgl::AnsiString("wrong_z_comparison"), parsed_mask)
        || parsed_mask
            != hgl::graph::kModelExpansionFlagFaultWrongZComparison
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
            != hgl::graph::kModelExpansionFlagFaultWrongWorldTransform
        || !CullDiagnosticComparator::ParseFaultName(
            hgl::AnsiString("wrong_identity"), parsed_mask)
        || parsed_mask
            != hgl::graph::kModelExpansionFlagFaultWrongIdentity)
    {
        GLogError(u8"Cull diagnostic transform/identity fault parsing failed");
        return 12;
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
