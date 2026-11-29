#pragma once

#include <cstdint>

namespace hgl::ecs
{
    struct HZBProductionEvidence
    {
        bool hzb_mip_match = false;
        bool reference_identity_match = false;
        bool zero_misculled = false;
        bool dynamic_recovery_valid = false;
        bool performance_gain_valid = false;

        bool IsComplete() const
        {
            return hzb_mip_match
                && reference_identity_match
                && zero_misculled
                && dynamic_recovery_valid
                && performance_gain_valid;
        }
    };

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
        bool PublishFinal(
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
        void SetProductionEvidence(const HZBProductionEvidence &evidence)
        {
            production_evidence_ = evidence;
        }
        bool IsProductionEnableAllowed() const
        {
            return production_evidence_.IsComplete();
        }
        const HZBProductionEvidence &GetProductionEvidence() const
        {
            return production_evidence_;
        }

    private:
        bool completed_ = false;
        bool published_ = false;
        uint32_t completed_world_ = 0u;
        uint32_t completed_frame_ = 0u;
        uint32_t history_world_ = 0u;
        uint32_t history_frame_ = 0u;
        HZBProductionEvidence production_evidence_;
    };
}
