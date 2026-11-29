#include <hgl/ecs/support/cull/HZBDiagnosticHistoryGate.h>

namespace hgl::ecs
{
    bool HZBDiagnosticHistoryGate::HasHistory() const
    {
        return published_
            && history_world_ != 0u
            && completed_;
    }

    bool HZBDiagnosticHistoryGate::IsValidFor(
        uint32_t world_id,
        uint32_t frame_serial) const
    {
        if (!HasHistory())
            return false;
        if (world_id == 0u || world_id != history_world_)
            return false;
        if (frame_serial <= history_frame_)
            return false;

        return frame_serial - history_frame_ == 1u;
    }

    bool HZBDiagnosticHistoryGate::MarkGPUComplete(
        uint32_t world_id,
        uint32_t frame_serial)
    {
        if (world_id == 0u)
            return false;
        completed_world_ = world_id;
        completed_frame_ = frame_serial;
        completed_ = true;
        published_ = false;
        return true;
    }

    bool HZBDiagnosticHistoryGate::Publish(
        uint32_t world_id,
        uint32_t frame_serial,
        uint32_t candidate_count,
        uint32_t early_count,
        uint32_t residual_count,
        uint32_t late_count,
        uint32_t rejected_count,
        uint32_t final_count)
    {
        if (!completed_
            || world_id != completed_world_
            || frame_serial != completed_frame_)
            return false;
        if (early_count + residual_count != candidate_count)
            return false;
        if (late_count + rejected_count != residual_count)
            return false;
        if (early_count + late_count != final_count)
            return false;

        history_world_ = world_id;
        history_frame_ = frame_serial;
        published_ = true;
        return true;
    }

    bool HZBDiagnosticHistoryGate::PublishFinal(
        const uint32_t world_id,
        const uint32_t frame_serial,
        const uint32_t candidate_count,
        const uint32_t early_count,
        const uint32_t residual_count,
        const uint32_t late_count,
        const uint32_t rejected_count,
        const uint32_t final_count)
    {
        if (early_count + residual_count != candidate_count
            || late_count + rejected_count != residual_count
            || early_count + late_count != final_count)
            return false;
        return Publish(world_id, frame_serial, candidate_count,
                       early_count, residual_count, late_count,
                       rejected_count, final_count);
    }

    void HZBDiagnosticHistoryGate::Invalidate()
    {
        completed_ = false;
        published_ = false;
        completed_world_ = 0u;
        completed_frame_ = 0u;
        history_world_ = 0u;
        history_frame_ = 0u;
    }
}
