#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include <hgl/shader/contract/GpuCullContract.h>
#include <hgl/log/Log.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    uint32_t failed = 0;

    const uint32_t diagnostic_records =
        hgl::scene::kModelExpansionFlagDiagnosticRecords;
    const uint32_t diagnostic_stage_bits =
        hgl::scene::kModelExpansionDiagnosticStageMask
        << hgl::scene::kModelExpansionDiagnosticStageShift;
    if ((diagnostic_records & diagnostic_stage_bits) != 0u
        || (diagnostic_records
            & (hgl::scene::kModelExpansionFlagCullBypass
               | hgl::scene::kModelExpansionFlagDiagnosticCumulative
               | hgl::scene::kModelExpansionFlagDiagnosticIsolated)) != 0u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic record flag overlaps control or stage bits");
    }

    CullDiagnosticGPURecord gpu_record{
        17u, 3u, 2u, 14u, 22u,
        CullDiagnosticStageMask(CullDiagnosticFilterStage::S3EntityFrustum)
            | CullDiagnosticStageMask(CullDiagnosticFilterStage::S5PartHiZ),
        CullDiagnosticStageMask(CullDiagnosticFilterStage::S5PartHiZ),
        81u,
        3u, 10u, 20u, 40u, 50u, 0.75f, 0.82f,
        PackCullDiagnosticHZBSampledPhase(1u, 2u)
    };
    if (gpu_record.entity_index != 17u
        || gpu_record.evaluated_stage_mask
            != (CullDiagnosticStageMask(CullDiagnosticFilterStage::S3EntityFrustum)
                | CullDiagnosticStageMask(CullDiagnosticFilterStage::S5PartHiZ))
        || gpu_record.rejected_stage_mask
            != CullDiagnosticStageMask(CullDiagnosticFilterStage::S5PartHiZ)
        || gpu_record.hzb_mip != 3u
        || gpu_record.meshlet_row != 81u
        || gpu_record.screen_texel_min_x != 10u
        || gpu_record.screen_texel_max_y != 50u
        || gpu_record.nearest_depth != 0.75f
        || gpu_record.hzb_extreme_depth != 0.82f
        || UnpackCullDiagnosticHZBSampled(gpu_record.hzb_sampled_and_phase) != 1u
        || UnpackCullDiagnosticCullPhase(gpu_record.hzb_sampled_and_phase) != 2u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic GPU record stage masks failed");
    }

    if (PackCullDiagnosticHZBSampledPhase(0u, 0u) != 0u
        || PackCullDiagnosticHZBSampledPhase(3u, 1u) != 0x0103u
        || PackCullDiagnosticHZBSampledPhase(0xFFu, 2u) != 0x02FFu
        || UnpackCullDiagnosticHZBSampled(0x02FFu) != 0xFFu
        || UnpackCullDiagnosticCullPhase(0x02FFu) != 2u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic sampled/phase packing contract failed");
    }

    using hgl::shader::contract::CullOutputStream;
    using hgl::shader::contract::CullPhaseMode;
    using hgl::shader::contract::ShouldResetCullDiagnosticHeader;
    if (!ShouldResetCullDiagnosticHeader(
            CullPhaseMode::SinglePhase, CullOutputStream::MainEarly)
        || !ShouldResetCullDiagnosticHeader(
            CullPhaseMode::TwoPhaseEarly, CullOutputStream::MainEarly)
        || ShouldResetCullDiagnosticHeader(
            CullPhaseMode::TwoPhaseLate, CullOutputStream::MainLate)
        || ShouldResetCullDiagnosticHeader(
            CullPhaseMode::TwoPhaseLate, CullOutputStream::Shadow))
    {
        ++failed;
        GLogError(u8"Cull diagnostic header reset policy failed");
    }

    const uint32_t cumulative =
        hgl::scene::kModelExpansionFlagDiagnosticCumulative
        | (static_cast<uint32_t>(CullDiagnosticFilterStage::S5PartHiZ)
           << hgl::scene::kModelExpansionDiagnosticStageShift);
    if ((cumulative & hgl::scene::kModelExpansionFlagDiagnosticCumulative) == 0u
        || ((cumulative >> hgl::scene::kModelExpansionDiagnosticStageShift)
            & hgl::scene::kModelExpansionDiagnosticStageMask)
           != static_cast<uint32_t>(CullDiagnosticFilterStage::S5PartHiZ))
    {
        ++failed;
        GLogError(u8"Cull diagnostic cumulative arena flag encoding failed");
    }

    const uint32_t isolated =
        hgl::scene::kModelExpansionFlagDiagnosticIsolated
        | (static_cast<uint32_t>(CullDiagnosticFilterStage::S8MeshletHiZ)
           << hgl::scene::kModelExpansionDiagnosticStageShift);
    if ((isolated & hgl::scene::kModelExpansionFlagDiagnosticIsolated) == 0u
        || ((isolated >> hgl::scene::kModelExpansionDiagnosticStageShift)
            & hgl::scene::kModelExpansionDiagnosticStageMask)
           != static_cast<uint32_t>(CullDiagnosticFilterStage::S8MeshletHiZ))
    {
        ++failed;
        GLogError(u8"Cull diagnostic isolated arena flag encoding failed");
    }

    const CullDiagnosticIdentity valid_identity{
        17u, 3u, 2u, 14u, 81u, 5u, 6u, 22u
    };
    if (!valid_identity.IsValid())
    {
        ++failed;
        GLogError(u8"Cull diagnostic valid identity rejected");
    }

    CullDiagnosticIdentity invalid_identity = valid_identity;
    invalid_identity.entity_generation = 0u;
    if (!invalid_identity.IsValid())
    {
        ++failed;
        GLogError(u8"Cull diagnostic must preserve a same-frame zero-generation identity");
    }
    invalid_identity = valid_identity;
    invalid_identity.geometry_id = 0u;
    if (invalid_identity.IsValid())
    {
        ++failed;
        GLogError(u8"Cull diagnostic must reject an identity with zero geometry");
    }

    CullDiagnosticIdentity same_identity = valid_identity;
    same_identity.instance_row += 1u;
    same_identity.bucket_slot += 1u;
    CullDiagnosticIdentity other_identity = valid_identity;
    other_identity.meshlet_row = 82u;
    if (!(valid_identity == same_identity)
        || valid_identity != same_identity
        || !(valid_identity != other_identity))
    {
        ++failed;
        GLogError(u8"Cull diagnostic identity equality contract failed");
    }

    CullDiagnosticRequest request;
    request.execution = CullDiagnosticExecution::Isolated;
    request.mode = CullDiagnosticMode::TwoPhase;
    request.temporal_phase = CullDiagnosticTemporalPhase::Late;
    request.EnableStage(CullDiagnosticFilterStage::S5PartHiZ);
    request.EnableStage(CullDiagnosticFilterStage::S8MeshletHiZ);
    request.EnableCapturePoint(CullDiagnosticCapturePoint::T1EarlyDepth);
    request.EnableCapturePoint(CullDiagnosticCapturePoint::T7HistoryPublish);
    request.fault_mask = 512u;

    if (static_cast<uint32_t>(CullDiagnosticCullPhase::Candidate) != 0u
        || static_cast<uint32_t>(CullDiagnosticCullPhase::Early) != 1u
        || static_cast<uint32_t>(CullDiagnosticCullPhase::Residual) != 2u
        || static_cast<uint32_t>(CullDiagnosticCullPhase::Late) != 3u
        || static_cast<uint32_t>(CullDiagnosticCullPhase::Final) != 4u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic phase numbering failed");
    }

    if (!request.IsStageEnabled(CullDiagnosticFilterStage::S5PartHiZ)
        || !request.IsStageEnabled(CullDiagnosticFilterStage::S8MeshletHiZ)
        || request.IsStageEnabled(CullDiagnosticFilterStage::S4PartFrustum))
    {
        ++failed;
        GLogError(u8"Cull diagnostic filter-stage mask failed");
    }
    if (!request.IsCapturePointEnabled(CullDiagnosticCapturePoint::T1EarlyDepth)
        || !request.IsCapturePointEnabled(CullDiagnosticCapturePoint::T7HistoryPublish)
        || request.IsCapturePointEnabled(CullDiagnosticCapturePoint::T2EarlyHZB))
    {
        ++failed;
        GLogError(u8"Cull diagnostic capture-point mask failed");
    }

    const uint32_t all_stages = CullDiagnosticAllFilterStagesMask();
    for (uint32_t stage = 0u;
         stage <= static_cast<uint32_t>(CullDiagnosticFilterStage::S9Accumulated);
         ++stage)
    {
        if ((all_stages & (1u << stage)) == 0u)
        {
            ++failed;
            GLogError(u8"Cull diagnostic all-stages mask missing stage=%u", stage);
        }
    }

    const uint32_t all_capture_points =
        CullDiagnosticAllCapturePointsMask();
    for (uint32_t point = 0u;
         point <= static_cast<uint32_t>(CullDiagnosticCapturePoint::T7HistoryPublish);
         ++point)
    {
        if ((all_capture_points & (1u << point)) == 0u)
        {
            ++failed;
            GLogError(u8"Cull diagnostic all-capture mask missing point=%u", point);
        }
    }

    const CullDiagnosticDecision decision{
        valid_identity,
        CullDiagnosticTemporalPhase::Late,
        CullDiagnosticFilterStage::S8MeshletHiZ,
        CullDiagnosticOutcome::Rejected,
        static_cast<uint32_t>(CullDiagnosticFilterStage::S8MeshletHiZ),
        3u,
        10u,
        20u,
        40u,
        50u,
        0.75f,
        0.82f
    };
    if (decision.temporal_phase != CullDiagnosticTemporalPhase::Late
        || decision.filter_stage != CullDiagnosticFilterStage::S8MeshletHiZ
        || decision.outcome != CullDiagnosticOutcome::Rejected
        || decision.identity != valid_identity)
    {
        ++failed;
        GLogError(u8"Cull diagnostic decision record contract failed");
    }

    CullDiagnosticSnapshot snapshot;
    if (snapshot.status != CullDiagnosticStatus::Queued
        || snapshot.error != CullDiagnosticError::None
        || snapshot.run_id != 0u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic snapshot default contract failed");
    }

    if (failed != 0u)
        return 1;

    GLogInfo(u8"TestCullDiagnosticContract: all contracts passed");
    return 0;
}
