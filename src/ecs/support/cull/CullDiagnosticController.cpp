#include <hgl/ecs/support/cull/CullDiagnosticController.h>
#include <hgl/time/Time.h>

namespace hgl::ecs
{
    CullDiagnosticController &CullDiagnosticController::GetActive()
    {
        static CullDiagnosticController controller;
        return controller;
    }

    uint64_t CullDiagnosticController::Start(
        const CullDiagnosticRequest &request)
    {
        if (active_run_id_ != 0u
            && active_snapshot_.status != CullDiagnosticStatus::Ready
            && active_snapshot_.status != CullDiagnosticStatus::Failed
            && active_snapshot_.status != CullDiagnosticStatus::Cancelled)
            return 0u;
        if (capture_info_.request_id != 0u)
            return 0u;

        if (request.stage_mask == 0u
            || request.snapshot_world_id == 0u
            || request.frame_limit > kMaximumFrameLimit
            || request.max_records > kMaximumMaxRecords)
            return 0u;

        CullDiagnosticRequest normalized = request;
        if (normalized.frame_limit == 0u)
            normalized.frame_limit = kDefaultFrameLimit;
        if (normalized.max_records == 0u)
            normalized.max_records = kDefaultMaxRecords;

        if (normalized.frame_limit > kMaximumFrameLimit
            || normalized.max_records > kMaximumMaxRecords)
            return 0u;

        active_run_id_ = next_run_id_++;
        active_request_ = normalized;
        active_snapshot_ = CullDiagnosticSnapshot{};
        active_snapshot_.status = CullDiagnosticStatus::Queued;
        active_snapshot_.run_id = active_run_id_;
        active_snapshot_.snapshot_id = active_run_id_;
        active_snapshot_.source_world_id = normalized.snapshot_world_id;
        active_snapshot_.source_frame_serial = normalized.snapshot_frame_serial;
        active_snapshot_.history_frame_serial = normalized.history_frame_serial;
        captured_point_mask_ = 0u;
        capture_info_ = CullDiagnosticCaptureInfo{};
        decisions_.Clear();
        timeout_us_ = hgl::GetUptimeUs() + 30000000u;
        return active_run_id_;
    }

    bool CullDiagnosticController::Cancel(uint64_t run_id)
    {
        if (run_id == 0u || run_id != active_run_id_)
            return false;
        if (active_snapshot_.status == CullDiagnosticStatus::Ready
            || active_snapshot_.status == CullDiagnosticStatus::Failed
            || active_snapshot_.status == CullDiagnosticStatus::Cancelled)
            return false;

        active_snapshot_.status = CullDiagnosticStatus::Cancelled;
        active_snapshot_.error = CullDiagnosticError::Cancelled;
        return true;
    }

    bool CullDiagnosticController::Fail(
        uint64_t run_id,
        CullDiagnosticError error)
    {
        if (run_id == 0u || run_id != active_run_id_)
            return false;
        if (error == CullDiagnosticError::None)
            return false;

        active_snapshot_.status = CullDiagnosticStatus::Failed;
        active_snapshot_.error = error;
        return true;
    }

    bool CullDiagnosticController::MarkWaiting(uint64_t run_id)
    {
        if (run_id != active_run_id_)
            return false;
        if (active_snapshot_.status == CullDiagnosticStatus::Failed
            || active_snapshot_.status == CullDiagnosticStatus::Cancelled
            || active_snapshot_.status == CullDiagnosticStatus::Ready)
            return false;

        active_snapshot_.status = CullDiagnosticStatus::Waiting;
        return true;
    }

    bool CullDiagnosticController::MarkRunning(uint64_t run_id)
    {
        if (run_id != active_run_id_)
            return false;
        if (active_snapshot_.status == CullDiagnosticStatus::Failed
            || active_snapshot_.status == CullDiagnosticStatus::Cancelled
            || active_snapshot_.status == CullDiagnosticStatus::Ready)
            return false;

        active_snapshot_.status = CullDiagnosticStatus::Running;
        return true;
    }

    bool CullDiagnosticController::MarkReady(uint64_t run_id)
    {
        if (run_id != active_run_id_)
            return false;
        if (active_snapshot_.status == CullDiagnosticStatus::Failed
            || active_snapshot_.status == CullDiagnosticStatus::Cancelled)
            return false;

        active_snapshot_.status = CullDiagnosticStatus::Ready;
        active_snapshot_.error = CullDiagnosticError::None;
        return true;
    }

    bool CullDiagnosticController::MarkCapturePointCaptured(
        uint64_t run_id,
        CullDiagnosticCapturePoint point)
    {
        if (run_id != active_run_id_)
            return false;
        if (!active_request_.IsCapturePointEnabled(point))
            return false;

        captured_point_mask_ |=
            CullDiagnosticCaptureMask(point);
        return true;
    }

    bool CullDiagnosticController::SetCaptureInfo(
        uint64_t run_id,
        const CullDiagnosticCaptureInfo &info)
    {
        if (run_id != active_run_id_
            || info.resource_id == 0u
            || info.byte_count == 0u)
            return false;

        capture_info_.resource_id = info.resource_id;
        capture_info_.buffer_offset = info.buffer_offset;
        capture_info_.byte_count = info.byte_count;
        capture_info_.frame_serial = info.frame_serial;
        capture_info_.record_capacity = info.record_capacity;
        if (active_snapshot_.source_frame_serial == 0u)
            active_snapshot_.source_frame_serial = info.frame_serial;
        return true;
    }

    bool CullDiagnosticController::SetCaptureRequestId(
        uint64_t run_id,
        uint64_t request_id)
    {
        if (run_id != active_run_id_
            || request_id == 0u
            || capture_info_.resource_id == 0u
            || capture_info_.request_id != 0u)
            return false;

        capture_info_.request_id = request_id;
        return true;
    }

    bool CullDiagnosticController::SetRecordCounts(
        uint64_t run_id,
        uint32_t record_count,
        uint32_t overflow_count)
    {
        if (run_id != active_run_id_)
            return false;

        active_snapshot_.diagnostic_record_count = record_count;
        active_snapshot_.diagnostic_overflow_count = overflow_count;
        return true;
    }

    bool CullDiagnosticController::UpdatePartitionCounts(
        uint64_t run_id,
        uint32_t candidate_count,
        uint32_t early_count,
        uint32_t residual_count,
        uint32_t late_count,
        uint32_t rejected_count,
        uint32_t final_count)
    {
        if (run_id != active_run_id_)
            return false;
        if (early_count + residual_count != candidate_count)
            return Fail(run_id, CullDiagnosticError::GPUIncomplete);
        if (late_count + rejected_count != residual_count)
            return Fail(run_id, CullDiagnosticError::GPUIncomplete);
        if (early_count + late_count != final_count)
            return Fail(run_id, CullDiagnosticError::GPUIncomplete);

        active_snapshot_.candidate_count = candidate_count;
        active_snapshot_.early_count = early_count;
        active_snapshot_.residual_count = residual_count;
        active_snapshot_.late_count = late_count;
        active_snapshot_.rejected_count = rejected_count;
        active_snapshot_.final_count = final_count;
        return true;
    }

    bool CullDiagnosticController::AddDecision(
        uint64_t run_id,
        const CullDiagnosticDecision &decision)
    {
        if (run_id != active_run_id_)
            return false;
        if (decisions_.GetCount()
            >= static_cast<int>(active_request_.max_records))
            return false;
        if (!decision.identity.IsRejectionSelectorValid())
            return false;

        decisions_.Add(decision);
        return true;
    }

    bool CullDiagnosticController::TickTimeout(uint64_t now_us)
    {
        if (active_run_id_ == 0u)
            return false;
        if (active_snapshot_.status == CullDiagnosticStatus::Ready
            || active_snapshot_.status == CullDiagnosticStatus::Failed
            || active_snapshot_.status == CullDiagnosticStatus::Cancelled)
            return false;
        if (timeout_us_ == 0u || now_us <= timeout_us_)
            return false;

        active_snapshot_.status = CullDiagnosticStatus::Failed;
        active_snapshot_.error = CullDiagnosticError::GPUIncomplete;
        return true;
    }

    bool CullDiagnosticController::GetSnapshot(
        uint64_t run_id,
        CullDiagnosticSnapshot &out_snapshot) const
    {
        if (run_id != active_run_id_)
            return false;
        out_snapshot = active_snapshot_;
        return true;
    }

    bool CullDiagnosticController::GetCaptureInfo(
        uint64_t run_id,
        CullDiagnosticCaptureInfo &out_info) const
    {
        if (run_id != active_run_id_
            || capture_info_.resource_id == 0u)
            return false;
        out_info = capture_info_;
        return true;
    }

    const CullDiagnosticRequest *CullDiagnosticController::GetRequest(
        uint64_t run_id) const
    {
        return run_id == active_run_id_
            ? &active_request_
            : nullptr;
    }

    bool CullDiagnosticController::IsCapturePointCaptured(
        uint64_t run_id,
        CullDiagnosticCapturePoint point) const
    {
        if (run_id != active_run_id_)
            return false;
        return (captured_point_mask_
            & CullDiagnosticCaptureMask(point)) != 0u;
    }

    const hgl::ValueArray<CullDiagnosticDecision> &
    CullDiagnosticController::GetDecisions(uint64_t run_id) const
    {
        static const hgl::ValueArray<CullDiagnosticDecision> empty;
        return run_id == active_run_id_
            ? decisions_
            : empty;
    }

    void CullDiagnosticController::Reset()
    {
        active_run_id_ = 0u;
        active_request_ = CullDiagnosticRequest{};
        active_snapshot_ = CullDiagnosticSnapshot{};
        timeout_us_ = 0u;
        captured_point_mask_ = 0u;
        capture_info_ = CullDiagnosticCaptureInfo{};
        decisions_.Clear();
    }
}
