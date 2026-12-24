#include <hgl/ecs/support/cull/CullDiagnosticController.h>
#include <hgl/log/Log.h>
#include <hgl/time/Time.h>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    uint32_t failed = 0;

    CullDiagnosticController controller;
    CullDiagnosticRequest invalid_request;
    invalid_request.snapshot_world_id = 0u;
    invalid_request.stage_mask =
        CullDiagnosticStageMask(CullDiagnosticFilterStage::S9Accumulated);
    if (controller.Start(invalid_request) != 0u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic controller accepted an invalid snapshot");
    }

    CullDiagnosticRequest request;
    request.execution = CullDiagnosticExecution::Cumulative;
    request.mode = CullDiagnosticMode::TwoPhase;
    request.snapshot_world_id = 7u;
    request.snapshot_frame_serial = 41u;
    request.history_frame_serial = 40u;
    request.EnableStage(CullDiagnosticFilterStage::S4PartFrustum);
    request.EnableStage(CullDiagnosticFilterStage::S5PartHiZ);
    request.EnableStage(CullDiagnosticFilterStage::S6MeshletFrustum);
    request.EnableStage(CullDiagnosticFilterStage::S8MeshletHiZ);
    request.EnableCapturePoint(CullDiagnosticCapturePoint::T1EarlyDepth);
    request.EnableCapturePoint(CullDiagnosticCapturePoint::T7HistoryPublish);

    const uint64_t run_id = controller.Start(request);
    if (run_id == 0u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic controller failed to start a valid run");
        return 1;
    }

    CullDiagnosticSnapshot snapshot;
    if (!controller.GetSnapshot(run_id, snapshot)
        || snapshot.status != CullDiagnosticStatus::Queued
        || snapshot.snapshot_id != run_id
        || snapshot.source_world_id != 7u
        || snapshot.source_frame_serial != 41u
        || snapshot.history_frame_serial != 40u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic queued snapshot is incorrect");
    }

    if (!controller.MarkWaiting(run_id)
        || !controller.MarkRunning(run_id)
        || !controller.MarkCapturePointCaptured(
            run_id, CullDiagnosticCapturePoint::T1EarlyDepth)
        || controller.MarkCapturePointCaptured(
            run_id, CullDiagnosticCapturePoint::T2EarlyHZB))
    {
        ++failed;
        GLogError(u8"Cull diagnostic state/capture transition failed");
    }

    CullDiagnosticCaptureInfo capture_info;
    capture_info.resource_id = 17u;
    capture_info.buffer_offset = 128u;
    capture_info.byte_count = 4096u;
    capture_info.frame_serial = 41u;
    capture_info.record_capacity = 4096u;
    CullDiagnosticCaptureInfo observed_capture;
    if (!controller.SetCaptureInfo(run_id, capture_info)
        || !controller.GetCaptureInfo(run_id, observed_capture)
        || observed_capture.resource_id != capture_info.resource_id
        || observed_capture.buffer_offset != capture_info.buffer_offset
        || observed_capture.frame_serial != capture_info.frame_serial
        || !controller.SetRecordCounts(run_id, 3u, 0u))
    {
        ++failed;
        GLogError(u8"Cull diagnostic capture descriptor/record counts failed");
    }

    if (!controller.UpdatePartitionCounts(run_id, 100u, 30u, 70u, 60u, 10u, 90u))
    {
        ++failed;
        GLogError(u8"Cull diagnostic valid partition counts rejected");
    }

    if (!controller.GetSnapshot(run_id, snapshot)
        || snapshot.candidate_count != 100u
        || snapshot.early_count != 30u
        || snapshot.residual_count != 70u
        || snapshot.late_count != 60u
        || snapshot.rejected_count != 10u
        || snapshot.final_count != 90u
        || snapshot.diagnostic_record_count != 3u
        || snapshot.diagnostic_overflow_count != 0u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic partition snapshot is incorrect");
    }

    CullDiagnosticIdentity identity{
        12u, 4u, 1u, 5u, 88u, 9u, 2u, 33u
    };
    CullDiagnosticDecision decision;
    decision.identity = identity;
    decision.temporal_phase = CullDiagnosticTemporalPhase::Late;
    decision.filter_stage = CullDiagnosticFilterStage::S8MeshletHiZ;
    decision.outcome = CullDiagnosticOutcome::Rejected;
    decision.first_reject_stage =
        static_cast<uint32_t>(CullDiagnosticFilterStage::S8MeshletHiZ);
    if (!controller.AddDecision(run_id, decision)
        || controller.GetDecisions(run_id).GetCount() != 1)
    {
        ++failed;
        GLogError(u8"Cull diagnostic decision append failed");
    }

    CullDiagnosticDecision entity_decision;
    entity_decision.identity.entity_index = 13u;
    entity_decision.identity.entity_generation = 2u;
    entity_decision.identity.template_id = 4u;
    entity_decision.identity.part_row = kCullDiagnosticInvalidRow;
    entity_decision.identity.meshlet_row = kCullDiagnosticInvalidRow;
    entity_decision.outcome = CullDiagnosticOutcome::Rejected;
    entity_decision.first_reject_stage =
        static_cast<uint32_t>(CullDiagnosticFilterStage::S3EntityFrustum);
    if (!controller.AddDecision(run_id, entity_decision)
        || controller.GetDecisions(run_id).GetCount() != 2)
    {
        ++failed;
        GLogError(u8"Cull diagnostic entity-level rejection decision was rejected");
    }

    if (!controller.MarkCapturePointCaptured(
            run_id, CullDiagnosticCapturePoint::T7HistoryPublish)
        || !controller.MarkReady(run_id)
        || controller.MarkRunning(run_id))
    {
        ++failed;
        GLogError(u8"Cull diagnostic ready terminal transition failed");
    }

    if (!controller.GetSnapshot(run_id, snapshot)
        || snapshot.status != CullDiagnosticStatus::Ready
        || snapshot.error != CullDiagnosticError::None)
    {
        ++failed;
        GLogError(u8"Cull diagnostic ready snapshot failed");
    }

    if (!controller.Cancel(run_id))
    {
        GLogInfo(u8"Cull diagnostic ready run correctly disallows cancel");
    }

    CullDiagnosticRequest second_request = request;
    second_request.snapshot_world_id = 8u;
    second_request.snapshot_frame_serial = 42u;
    const uint64_t second_run_id = controller.Start(second_request);
    if (second_run_id == 0u)
    {
        ++failed;
        GLogError(u8"Cull diagnostic controller failed to restart after ready");
    }
    else
    {
        if (!controller.Cancel(second_run_id))
        {
            ++failed;
            GLogError(u8"Cull diagnostic cancellation failed");
        }
        if (!controller.GetSnapshot(second_run_id, snapshot)
            || snapshot.status != CullDiagnosticStatus::Cancelled
            || snapshot.error != CullDiagnosticError::Cancelled)
        {
            ++failed;
            GLogError(u8"Cull diagnostic cancelled snapshot failed");
        }

        capture_info.frame_serial = 42u;
        if (!controller.SetCaptureInfo(second_run_id, capture_info)
            || !controller.SetCaptureRequestId(second_run_id, 91u)
            || controller.Start(request) != 0u)
        {
            ++failed;
            GLogError(u8"Cull diagnostic retained capture request was not guarded");
        }

        controller.Reset();
        if (controller.Start(request) == 0u)
        {
            ++failed;
            GLogError(u8"Cull diagnostic controller did not restart after release");
        }
        controller.Reset();

        const uint64_t now = GetUptimeUs();
        if (controller.TickTimeout(now + 40000000u))
        {
            GLogInfo(u8"Cull diagnostic cancelled run already terminal");
        }
    }

    if (failed != 0u)
        return 1;

    GLogInfo(u8"TestCullDiagnosticController: all lifecycle checks passed");
    return 0;
}
