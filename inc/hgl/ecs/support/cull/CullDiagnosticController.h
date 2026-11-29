#pragma once

#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs
{
    class CullDiagnosticController
    {
    public:
        static CullDiagnosticController &GetActive();

        static constexpr uint32_t kDefaultFrameLimit = 60u;
        static constexpr uint32_t kDefaultMaxRecords = 4096u;
        static constexpr uint32_t kMaximumFrameLimit = 300u;
        static constexpr uint32_t kMaximumMaxRecords = 1048576u;

        uint64_t Start(const CullDiagnosticRequest &request);
        bool Cancel(uint64_t run_id);
        bool Fail(uint64_t run_id, CullDiagnosticError error);
        bool MarkWaiting(uint64_t run_id);
        bool MarkRunning(uint64_t run_id);
        bool MarkReady(uint64_t run_id);
        bool MarkCapturePointCaptured(uint64_t run_id,
                                      CullDiagnosticCapturePoint point);
        bool UpdatePartitionCounts(uint64_t run_id,
                                   uint32_t candidate_count,
                                   uint32_t early_count,
                                   uint32_t residual_count,
                                   uint32_t late_count,
                                   uint32_t rejected_count,
                                   uint32_t final_count);
        bool AddDecision(uint64_t run_id,
                         const CullDiagnosticDecision &decision);

        bool TickTimeout(uint64_t now_us);
        bool GetSnapshot(uint64_t run_id,
                         CullDiagnosticSnapshot &out_snapshot) const;
        const CullDiagnosticRequest *GetRequest(uint64_t run_id) const;
        bool IsCapturePointCaptured(uint64_t run_id,
                                    CullDiagnosticCapturePoint point) const;
        const hgl::ValueArray<CullDiagnosticDecision> &GetDecisions(
            uint64_t run_id) const;
        uint64_t GetActiveRunId() const { return active_run_id_; }

        void Reset();

    private:
        uint64_t next_run_id_ = 1u;
        uint64_t active_run_id_ = 0u;
        CullDiagnosticRequest active_request_;
        CullDiagnosticSnapshot active_snapshot_;
        uint64_t timeout_us_ = 0u;
        uint32_t captured_point_mask_ = 0u;
        hgl::ValueArray<CullDiagnosticDecision> decisions_;
    };
}
