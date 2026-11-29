#pragma once

#include <cstdint>

namespace hgl::ecs
{
    class HZBDiagnosticHistoryGate
    {
    public:
        bool HasHistory() const;
        bool IsValidFor(uint32_t world_id,
                        uint32_t frame_serial) const;

        bool MarkGPUComplete(uint32_t world_id,
                             uint32_t frame_serial);
        bool Publish(
            uint32_t world_id,
            uint32_t frame_serial,
            uint32_t candidate_count,
            uint32_t early_count,
            uint32_t residual_count,
            uint32_t late_count,
            uint32_t rejected_count,
            uint32_t final_count);
        void Invalidate();

        uint32_t GetHistoryWorld() const { return history_world_; }
        uint32_t GetHistoryFrame() const { return history_frame_; }

    private:
        bool completed_ = false;
        bool published_ = false;
        uint32_t completed_world_ = 0u;
        uint32_t completed_frame_ = 0u;
        uint32_t history_world_ = 0u;
        uint32_t history_frame_ = 0u;
    };
}
