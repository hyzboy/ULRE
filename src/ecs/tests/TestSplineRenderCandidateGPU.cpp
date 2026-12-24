#include <hgl/ecs/support/spline/SplineCurveResidency.h>
#include <hgl/ecs/support/spline/SplineRenderCandidate.h>
#include <hgl/scene/ssbo/SplineRows.h>
#include <hgl/app/AppFramework.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/SharedRangeLeaseManager.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <cstring>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::ecs;
using namespace hgl::render::vulkan;
using hgl::scene::ssbo::SplineBatchInstanceRow;
using hgl::scene::ssbo::SplineCurveRow;
using hgl::scene::ssbo::SplineSectionRow;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"SplineRenderCandidateGPU FAIL: %s", what);
        }
    }

    void FillCurve(SplineLocalCurveSnapshot &curve, const uint32_t id, const uint32_t sections)
    {
        curve = SplineLocalCurveSnapshot{};
        curve.valid = true;
        curve.drawable = true;
        curve.section_count = sections;
        if (!curve.sections.Resize(static_cast<int>(sections)))
            return;
        for (uint32_t i = 0u; i < sections; ++i)
        {
            curve::SplineMeshSection &s = curve.sections[static_cast<int>(i)];
            s = curve::SplineMeshSection{};
            s.start_position = math::Vector3f(static_cast<float>(id), static_cast<float>(i), 0.25f);
            s.end_position = math::Vector3f(static_cast<float>(id), static_cast<float>(i) + 0.5f, 0.75f);
            s.start_tangent = math::Vector3f(0.0f, 1.0f, 0.0f);
            s.end_tangent = math::Vector3f(0.0f, 1.0f, 0.0f);
            s.start_normal = math::Vector3f(1.0f, 0.0f, 0.0f);
            s.end_normal = math::Vector3f(1.0f, 0.0f, 0.0f);
            s.start_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
            s.end_binormal = math::Vector3f(0.0f, 0.0f, 1.0f);
            s.start_scale = math::Vector3f(1.0f, 1.0f, 1.0f);
            s.end_scale = math::Vector3f(1.0f, 1.0f, 1.0f);
            s.start_width = 1.0f;
            s.end_width = 1.0f;
        }
    }

    SplineInstanceBinding MakeBinding(const SplineLocalCurveSnapshot *curve,
                                      const float tx = 0.0f)
    {
        SplineInstanceBinding binding{};
        binding.valid = true;
        binding.curve = curve;
        binding.local_transform = glm::translate(glm::mat4(1.0f), glm::vec3(tx, 0.0f, 0.0f));
        binding.mapping.valid = true;
        binding.mapping.forward_axis = curve::SplineForwardAxis::Y;
        binding.mapping.range_start = 0.0f;
        binding.mapping.range_end = 1.0f;
        binding.mapping.source_bounds_min = math::Vector3f(-1.0f, -2.0f, -3.0f);
        binding.mapping.source_bounds_max = math::Vector3f(1.0f, 2.0f, 3.0f);
        binding.mapping.deform_params.forward_axis = curve::SplineForwardAxis::Y;
        binding.mapping.deform_params.local_axis_min = -2.0f;
        binding.mapping.deform_params.local_axis_max = 2.0f;
        return binding;
    }

    void MakeABAC(SplineLocalCacheSnapshot &snapshot,
                  SplineLocalCurveSnapshot &a,
                  SplineLocalCurveSnapshot &b,
                  SplineLocalCurveSnapshot &c)
    {
        FillCurve(a, 1.0f, 16u);
        FillCurve(b, 2.0f, 32u);
        FillCurve(c, 3.0f, 48u);
        snapshot = SplineLocalCacheSnapshot{};
        snapshot.valid = true;
        snapshot.drawable = true;
        snapshot.section_count = 16u;
        snapshot.instance_count = 4u;
        snapshot.bindings.Add(MakeBinding(&a, 0.0f));
        snapshot.bindings.Add(MakeBinding(&b, 1.0f));
        snapshot.bindings.Add(MakeBinding(&a, 2.0f));
        snapshot.bindings.Add(MakeBinding(&c, 3.0f));
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplineRenderCandidateGPU"));
    GLogInfo(u8"=== sc-sbind: Spline render candidate ABI/dedupe/rollback ===");

    AppFramework app(OS_TEXT("TestSplineRenderCandidateGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 Spline candidate 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    Check(device != nullptr, "device init");
    if (!device)
        return 1;

    // Scenario 1: A/B/A/C dedupes to 3 curves and 96 sections; rows match sc-sabi.
    {
        SharedRangeProofConfig proof_cfg;
        proof_cfg.max_ranges = 16u;
        SharedRangeProofRegistry proof;
        Check(proof.Init(device, proof_cfg, "SplineCandidateProof"), "proof init");
        ArenaRangePool curve_pool;
        ArenaRangePool section_pool;
        Check(curve_pool.Create(device, "SplineCurveCandidatePool", 16u, 8u, 9011u, 1u),
              "curve pool create");
        Check(section_pool.Create(device, "SplineSectionCandidatePool", 128u, 128u, 9012u, 1u),
              "section pool create");
        SharedRangeLeaseManager manager;
        Check(manager.Init(device, &proof), "lease manager init");
        Check(manager.RegisterPool(&curve_pool, "SplineCurveCandidatePool"), "curve pool register");
        Check(manager.RegisterPool(&section_pool, "SplineSectionCandidatePool"), "section pool register");

        SplineLocalCurveSnapshot a, b, c;
        SplineLocalCacheSnapshot snapshot;
        MakeABAC(snapshot, a, b, c);
        SplineRenderCandidate candidate;
        const char *reason = nullptr;
        Check(BuildSplineRenderCandidate(&manager, &curve_pool, &section_pool, snapshot, candidate, &reason),
              "A/B/A/C candidate build");
        Check(candidate.valid && candidate.error == scene::ssbo::SplineBatchLayoutError::Ok
              && candidate.instance_count == 4u && candidate.unique_curve_count == 3u
              && candidate.total_section_count == 96u,
              "A/B/A/C yields 4 instances, 3 unique curves, 96 sections");
        Check(candidate.header.version == scene::ssbo::kSplineBatchVersion
              && candidate.header.flags == 0u
              && candidate.header.forward_axis == 1u
              && candidate.header.instance_count == 4u
              && candidate.header.local_axis_min == -2.0f
              && candidate.header.local_axis_max == 2.0f
              && candidate.header.range_start == 0.0f && candidate.header.range_end == 1.0f,
              "header carries batch mapping and instance count");

        Check(candidate.residents.GetCount() == 3,
              "candidate holds three resident curve references");
        const uint64_t curve_first = candidate.residents.GetCount() == 3
            ? (*candidate.residents[0])->CurveRow() : 0u;
        const uint64_t section_first = candidate.residents.GetCount() == 3
            ? (*candidate.residents[0])->SectionFirstRow() : 0u;
        Check(curve_first != 0u && section_first != 0u
              && curve_pool.GetActiveCount() == 3u && section_pool.GetActiveCount() == 96u,
              "both pools hold exact unique ranges");

        const SplineCurveRow *curve_rows = static_cast<const SplineCurveRow *>(curve_pool.RowCPU(curve_first));
        Check(curve_rows && curve_rows[0].section_offset == section_first
              && curve_rows[0].section_count == 16u
              && curve_rows[1].section_offset == section_first + 16u
              && curve_rows[1].section_count == 32u
              && curve_rows[2].section_offset == section_first + 48u
              && curve_rows[2].section_count == 48u,
              "curve rows point to contiguous unique section ranges");

        Check(candidate.instance_rows.GetCount() == 4
              && candidate.residents.GetCount() == 3
              && candidate.instance_rows[0].curve_row == (*candidate.residents[0])->CurveRow()
              && candidate.instance_rows[1].curve_row == (*candidate.residents[1])->CurveRow()
              && candidate.instance_rows[2].curve_row == (*candidate.residents[0])->CurveRow()
              && candidate.instance_rows[3].curve_row == (*candidate.residents[2])->CurveRow()
              && candidate.instance_rows[0].curve_row == curve_first
              && candidate.instance_rows[1].curve_row == curve_first + 1u
              && candidate.instance_rows[3].curve_row == curve_first + 2u,
              "A/B/A/C instance rows share resident curve rows");
        Check(candidate.instance_rows[2].local_to_batch[12] == 2.0f
              && candidate.instance_rows[3].local_to_batch[12] == 3.0f
              && candidate.instance_rows[2].flags == 0u,
              "instance local transforms preserve column-major layout");

        const SplineSectionRow *sections = static_cast<const SplineSectionRow *>(
            section_pool.RowCPU(section_first));
        Check(sections[0].start_position[0] == 1.0f && sections[0].start_position[1] == 0.0f
              && sections[16].start_position[0] == 2.0f && sections[16].start_position[1] == 0.0f
              && sections[48].start_position[0] == 3.0f && sections[48].start_position[1] == 0.0f
              && sections[48 + 47].start_position[0] == 3.0f && sections[48 + 47].start_position[1] == 47.0f,
              "section rows packed once per unique curve");

        uint64_t expected_bytes = 0u;
        scene::ssbo::GetSplineBatchBytes(4u, expected_bytes);
        Check(candidate.batch_bytes.GetCount() == static_cast<int>(expected_bytes)
              && std::memcmp(candidate.batch_bytes.GetData(), &candidate.header,
                             sizeof(candidate.header)) == 0
              && std::memcmp(candidate.batch_bytes.GetData() + scene::ssbo::kSplineBatchInstanceTableOffset,
                             candidate.instance_rows.GetData(),
                             static_cast<size_t>(4u) * sizeof(SplineBatchInstanceRow)) == 0,
              "batch byte table matches sc-sabi header+row layout");
        Check(candidate.residents.GetCount() == 3
              && proof.QueryState((*candidate.residents[0])->curve_lease.generation) == SharedRangeState::Published
              && proof.QueryState((*candidate.residents[0])->section_lease.generation) == SharedRangeState::Published,
              "both resident leases published only after rows written");

        const char *abort_reason = nullptr;
        Check(AbortSplineRenderCandidate(&manager, candidate, &abort_reason),
              "candidate abort/retire accepted");
        proof.Collect();
        Check(manager.ReclaimConverged() == 99u
              && curve_pool.GetActiveCount() == 0u && section_pool.GetActiveCount() == 0u,
              "published candidate ranges reclaimed after proof convergence");
        manager.BeginClose();
        manager.Finalize(false);
    }

    // Scenario 2: allocation failure on second pool rolls back first lease.
    {
        SharedRangeProofConfig proof_cfg;
        proof_cfg.max_ranges = 1u;
        SharedRangeProofRegistry proof;
        Check(proof.Init(device, proof_cfg, "SplineCandidateRollbackProof"), "rollback proof init");
        ArenaRangePool curve_pool;
        ArenaRangePool section_pool;
        Check(curve_pool.Create(device, "SplineCurveRollbackPool", 16u, 8u, 9013u, 1u),
              "rollback curve pool create");
        Check(section_pool.Create(device, "SplineSectionRollbackPool", 128u, 128u, 9014u, 1u),
              "rollback section pool create");
        SharedRangeLeaseManager manager;
        Check(manager.Init(device, &proof), "rollback manager init");
        Check(manager.RegisterPool(&curve_pool, "SplineCurveRollbackPool")
              && manager.RegisterPool(&section_pool, "SplineSectionRollbackPool"),
              "rollback pools register");

        SplineLocalCurveSnapshot a, b, c;
        SplineLocalCacheSnapshot snapshot;
        MakeABAC(snapshot, a, b, c);
        SplineRenderCandidate candidate;
        const char *reason = nullptr;
        Check(!BuildSplineRenderCandidate(&manager, &curve_pool, &section_pool, snapshot, candidate, &reason)
              && !candidate.valid
              && reason && std::strcmp(reason, "section-pool-acquire-failed") == 0,
              "second lease failure rejects candidate");
        Check(curve_pool.GetActiveCount() == 0u && section_pool.GetActiveCount() == 0u
              && manager.GetStats().building_leases == 0u
              && manager.GetStats().published_leases == 0u,
              "first lease rolled back atomically with zero live rows");
        manager.BeginClose();
        manager.Finalize(false);
    }

    // Scenario 3: capacity precheck leaves pools untouched.
    {
        SharedRangeProofConfig proof_cfg;
        proof_cfg.max_ranges = 16u;
        SharedRangeProofRegistry proof;
        Check(proof.Init(device, proof_cfg, "SplineCandidateCapacityProof"), "capacity proof init");
        ArenaRangePool curve_pool;
        ArenaRangePool section_pool;
        Check(curve_pool.Create(device, "SplineCurveCapacityPool", 16u, 8u, 9015u, 1u),
              "capacity curve pool create");
        Check(section_pool.Create(device, "SplineSectionCapacityPool", 128u, 64u, 9016u, 1u),
              "capacity section pool create");
        SharedRangeLeaseManager manager;
        Check(manager.Init(device, &proof), "capacity manager init");
        Check(manager.RegisterPool(&curve_pool, "SplineCurveCapacityPool")
              && manager.RegisterPool(&section_pool, "SplineSectionCapacityPool"),
              "capacity pools register");

        SplineLocalCurveSnapshot a, b, c;
        SplineLocalCacheSnapshot snapshot;
        MakeABAC(snapshot, a, b, c);
        SplineRenderCandidate candidate;
        const char *reason = nullptr;
        Check(!BuildSplineRenderCandidate(&manager, &curve_pool, &section_pool, snapshot, candidate, &reason)
              && reason && std::strcmp(reason, "section-pool-capacity-exceeded") == 0
              && curve_pool.GetActiveCount() == 0u && section_pool.GetActiveCount() == 0u
              && proof.GetStats().registrations == 0u,
              "section capacity exhaustion rejected before any allocation");

        // Mixed mapping inside one batch must be rejected before allocation.
        snapshot.bindings[1].mapping.forward_axis = curve::SplineForwardAxis::Z;
        Check(!BuildSplineRenderCandidate(&manager, &curve_pool, &section_pool, snapshot, candidate, &reason)
              && reason && std::strcmp(reason, "mixed-batch-mapping") == 0
              && curve_pool.GetActiveCount() == 0u,
              "mixed batch mapping rejected");
        snapshot.bindings[1].mapping.forward_axis = curve::SplineForwardAxis::Y;

        // Invalid transform rejected before allocation.
        snapshot.bindings[2].local_transform[0][0] = 0.0f;
        Check(!BuildSplineRenderCandidate(&manager, &curve_pool, &section_pool, snapshot, candidate, &reason)
              && reason && std::strcmp(reason, "invalid-instance-transform") == 0
              && curve_pool.GetActiveCount() == 0u,
              "singular instance transform rejected");
        manager.BeginClose();
        manager.Finalize(false);
    }

    // Scenario 4: world-scoped residency shares curves across batches and views of
    // one world, isolates a second world, uploads only delta curves on revision
    // changes, and reclaims ranges after the last logical holder exits.
    {
        SharedRangeProofConfig proof_cfg;
        proof_cfg.max_ranges = 64u;
        SharedRangeProofRegistry proof;
        Check(proof.Init(device, proof_cfg, "SplineResidencyProof"), "residency proof init");
        ArenaRangePool curve_pool;
        ArenaRangePool section_pool;
        Check(curve_pool.Create(device, "SplineResidencyCurvePool", 16u, 32u, 9021u, 1u),
              "residency curve pool create");
        Check(section_pool.Create(device, "SplineResidencySectionPool", 128u, 512u, 9022u, 1u),
              "residency section pool create");
        SharedRangeLeaseManager manager;
        Check(manager.Init(device, &proof), "residency manager init");
        Check(manager.RegisterPool(&curve_pool, "SplineResidencyCurvePool")
              && manager.RegisterPool(&section_pool, "SplineResidencySectionPool"),
              "residency pools register");

        SplineCurveResidency world1;
        SplineCurveResidency world2;
        Check(world1.Init(&manager, &curve_pool, &section_pool)
              && world2.Init(&manager, &curve_pool, &section_pool),
              "two world residency tables init on shared device pools");

        SplineLocalCurveSnapshot a, b, c;
        SplineLocalCacheSnapshot abac;
        MakeABAC(abac, a, b, c);
        SplineRenderCandidate instanced;
        const char *reason = nullptr;
        Check(BuildSplineRenderCandidate(world1, abac, instanced, &reason)
              && instanced.valid && instanced.unique_curve_count == 3u
              && instanced.total_section_count == 96u
              && curve_pool.GetActiveCount() == 3u && section_pool.GetActiveCount() == 96u
              && manager.GetStats().publishes == 6u,
              "world1 A/B/A/C uploads three curves once");

        SplineLocalCacheSnapshot single_snapshot;
        single_snapshot.valid = true;
        single_snapshot.drawable = true;
        single_snapshot.section_count = 16u;
        single_snapshot.instance_count = 1u;
        single_snapshot.bindings.Add(MakeBinding(&a, 5.0f));
        SplineRenderCandidate single;
        Check(BuildSplineRenderCandidate(world1, single_snapshot, single, &reason)
              && single.valid && single.residents.GetCount() == 1
              && instanced.residents.GetCount() > 0
              && *single.residents[0] == *instanced.residents[0]
              && curve_pool.GetActiveCount() == 3u && section_pool.GetActiveCount() == 96u
              && manager.GetStats().publishes == 6u && manager.GetStats().acquisitions == 6u,
              "single and instanced holders in world1 share curve A without upload");

        SplineRenderCandidate second_view;
        Check(BuildSplineRenderCandidate(world1, abac, second_view, &reason)
              && second_view.valid && second_view.residents.GetCount() == 3
              && *second_view.residents[0] == *instanced.residents[0]
              && *second_view.residents[1] == *instanced.residents[1]
              && *second_view.residents[2] == *instanced.residents[2]
              && curve_pool.GetActiveCount() == 3u && section_pool.GetActiveCount() == 96u
              && manager.GetStats().publishes == 6u,
              "second view in world1 reuses all resident curves");

        SplineRenderCandidate world2_candidate;
        Check(BuildSplineRenderCandidate(world2, abac, world2_candidate, &reason)
              && world2_candidate.valid && world2_candidate.residents.GetCount() == 3
              && *world2_candidate.residents[0] != *instanced.residents[0]
              && *world2_candidate.residents[1] != *instanced.residents[1]
              && *world2_candidate.residents[2] != *instanced.residents[2]
              && curve_pool.GetActiveCount() == 6u && section_pool.GetActiveCount() == 192u
              && manager.GetStats().publishes == 12u,
              "second world has separate logical residency though device pools are shared");

        world2_candidate = SplineRenderCandidate{};
        proof.Collect();
        Check(manager.ReclaimConverged() == 99u
              && curve_pool.GetActiveCount() == 3u && section_pool.GetActiveCount() == 96u,
              "dropping second world candidate reclaims only its rows");
        world2.PruneExpired();
        Check(world2.GetLiveEntryCount() == 0u && world2.GetTrackedEntryCount() == 0u
              && world1.GetLiveEntryCount() == 3u,
              "second world table releases expired weak entries without touching world1");

        SplineLocalCurveSnapshot a2;
        FillCurve(a2, 4.0f, 16u);
        SplineLocalCacheSnapshot delta_snapshot;
        delta_snapshot.valid = true;
        delta_snapshot.drawable = true;
        delta_snapshot.section_count = 16u;
        delta_snapshot.instance_count = 4u;
        delta_snapshot.bindings.Add(MakeBinding(&a2, 0.0f));
        delta_snapshot.bindings.Add(MakeBinding(&b, 1.0f));
        delta_snapshot.bindings.Add(MakeBinding(&a2, 2.0f));
        delta_snapshot.bindings.Add(MakeBinding(&c, 3.0f));
        SplineRenderCandidate delta_candidate;
        const uint32_t publishes_before_delta = manager.GetStats().publishes;
        Check(BuildSplineRenderCandidate(world1, delta_snapshot, delta_candidate, &reason)
              && delta_candidate.valid && delta_candidate.unique_curve_count == 3u
              && delta_candidate.total_section_count == 96u
              && delta_candidate.residents.GetCount() == 3
              && *delta_candidate.residents[0] != *instanced.residents[0]
              && *delta_candidate.residents[1] == *instanced.residents[1]
              && *delta_candidate.residents[2] == *instanced.residents[2]
              && manager.GetStats().publishes == publishes_before_delta + 2u
              && curve_pool.GetActiveCount() == 4u && section_pool.GetActiveCount() == 112u,
              "one changed curve uploads only its delta rows while B and C stay resident");

        instanced = SplineRenderCandidate{};
        second_view = SplineRenderCandidate{};
        proof.Collect();
        Check(manager.ReclaimConverged() == 0u
              && curve_pool.GetActiveCount() == 4u && section_pool.GetActiveCount() == 112u
              && world1.GetLiveEntryCount() == 4u,
              "other holders pin shared curves after one candidate exits");
        single = SplineRenderCandidate{};
        delta_candidate = SplineRenderCandidate{};
        proof.Collect();
        Check(manager.ReclaimConverged() == 116u
              && curve_pool.GetActiveCount() == 0u && section_pool.GetActiveCount() == 0u,
              "last holder release lets all resident rows reclaim");
        world1.PruneExpired();
        Check(world1.GetLiveEntryCount() == 0u && world1.GetTrackedEntryCount() == 0u
              && manager.GetOutstandingCount() == 0u,
              "world residency table converges with no tracked weak entries");
        manager.BeginClose();
        manager.Finalize(false);
    }

    (void)app.Close();
    if (failed == 0)
    {
        GLogInfo(u8"=== TestSplineRenderCandidateGPU: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestSplineRenderCandidateGPU: %d checks, %d failed ===", checks, failed);
    return 1;
}
