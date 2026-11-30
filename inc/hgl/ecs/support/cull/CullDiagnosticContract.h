#pragma once

#include <cstddef>
#include <cstdint>

namespace hgl::ecs
{
    inline constexpr uint32_t kCullDiagnosticInvalidRow = 0xFFFFFFFFu;

    /// `hzb_sampled_and_phase` 打包口径（与 GLSL `cull_diagnostic_record.glsl` 一致）：
    /// [0..7] = hzb_sampled，[8..15] = cull_phase（0=Single, 1=Early, 2=Late）。
    inline constexpr uint32_t kCullDiagnosticHZBSampledMask = 0xFFu;
    inline constexpr uint32_t kCullDiagnosticCullPhaseShift = 8u;
    inline constexpr uint32_t kCullDiagnosticCullPhaseMask = 0xFFu;

    inline constexpr uint32_t PackCullDiagnosticHZBSampledPhase(
        const uint32_t sampled,
        const uint32_t cull_phase)
    {
        return (sampled & kCullDiagnosticHZBSampledMask)
             | ((cull_phase & kCullDiagnosticCullPhaseMask)
                << kCullDiagnosticCullPhaseShift);
    }

    inline constexpr uint32_t UnpackCullDiagnosticHZBSampled(
        const uint32_t packed)
    {
        return packed & kCullDiagnosticHZBSampledMask;
    }

    inline constexpr uint32_t UnpackCullDiagnosticCullPhase(
        const uint32_t packed)
    {
        return (packed >> kCullDiagnosticCullPhaseShift)
             & kCullDiagnosticCullPhaseMask;
    }

    struct alignas(16) CullDiagnosticGPUBufferHeader
    {
        uint32_t count = 0;
        uint32_t overflow = 0;
        uint32_t capacity = 0;
        uint32_t frame_serial = 0;
    };

    struct alignas(16) CullDiagnosticGPURecord
    {
        uint32_t entity_index = 0;
        uint32_t entity_generation = 0;
        uint32_t template_id = 0;
        uint32_t part_row = kCullDiagnosticInvalidRow; // Entity-level decision sentinel.
        uint32_t geometry_id = 0;
        uint32_t evaluated_stage_mask = 0;
        uint32_t rejected_stage_mask = 0;
        uint32_t meshlet_row = kCullDiagnosticInvalidRow; // Entity/Part decisions use the invalid sentinel.
        uint32_t hzb_mip = 0;
        uint32_t screen_texel_min_x = 0;
        uint32_t screen_texel_min_y = 0;
        uint32_t screen_texel_max_x = 0;
        uint32_t screen_texel_max_y = 0;
        float nearest_depth = 1.0f;
        float hzb_extreme_depth = 0.0f;
        uint32_t hzb_sampled_and_phase = 0; // [0..7] sampled, [8..15] cull phase
    };

    static_assert(sizeof(CullDiagnosticGPUBufferHeader) == 16,
                  "Cull diagnostic GPU header must remain 16 bytes");
    static_assert(sizeof(CullDiagnosticGPURecord) == 64,
                  "Cull diagnostic GPU record must remain 64 bytes");
    static_assert(offsetof(CullDiagnosticGPURecord, hzb_mip) == 32,
                  "Cull diagnostic HZB fields must follow identity fields");
    static_assert(offsetof(CullDiagnosticGPURecord, nearest_depth) == 52,
                  "Cull diagnostic HZB depth field offset changed");
    static_assert(offsetof(CullDiagnosticGPURecord, hzb_sampled_and_phase) == 60,
                  "Cull diagnostic HZB sampled/phase field offset changed");

    enum class CullDiagnosticExecution : uint8_t
    {
        Baseline,
        Cumulative,
        Isolated
    };

    enum class CullDiagnosticMode : uint8_t
    {
        Reference,
        TwoPhase
    };

    enum class CullDiagnosticTemporalPhase : uint8_t
    {
        Reference,
        Early,
        Late,
        Final
    };

    enum class CullDiagnosticCullPhase : uint8_t
    {
        Candidate,
        Early,
        Residual,
        Late,
        Final
    };

    enum class CullDiagnosticFilterStage : uint8_t
    {
        S0Reference,
        S1HZBMip0,
        S2HZBReduce,
        S3EntityFrustum,
        S4PartFrustum,
        S5PartHiZ,
        S6MeshletFrustum,
        S7MeshletCone,
        S8MeshletHiZ,
        S9Accumulated
    };

    enum class CullDiagnosticCapturePoint : uint8_t
    {
        T0HistoryPartition,
        T1EarlyDepth,
        T2EarlyHZB,
        T3PartResidual,
        T4MeshletResidual,
        T5LateDepth,
        T6FinalUnion,
        T7HistoryPublish
    };

    enum class CullDiagnosticStatus : uint8_t
    {
        Queued,
        Waiting,
        Running,
        Ready,
        Failed,
        Cancelled
    };

    enum class CullDiagnosticOutcome : uint8_t
    {
        NotEvaluated,
        Passed,
        Rejected,
        Bypassed,
        Invalid
    };

    enum class CullDiagnosticError : uint8_t
    {
        None,
        InvalidStage,
        InvalidSnapshot,
        UnsupportedFormat,
        Overflow,
        HistoryInvalid,
        GPUIncomplete,
        Cancelled
    };

    struct CullDiagnosticIdentity
    {
        uint32_t entity_index = 0;
        uint32_t entity_generation = 0;
        uint32_t template_id = 0;
        uint32_t part_row = 0;
        uint32_t meshlet_row = 0;
        uint32_t instance_row = 0;
        uint32_t bucket_slot = 0;
        uint32_t geometry_id = 0;

        bool IsValid() const
        {
            return geometry_id != 0u;
        }

        bool IsRejectionSelectorValid() const
        {
            if (part_row == kCullDiagnosticInvalidRow)
                return meshlet_row == kCullDiagnosticInvalidRow
                    && (template_id != 0u || geometry_id != 0u);
            return geometry_id != 0u;
        }

        bool operator==(const CullDiagnosticIdentity &rhs) const
        {
            return entity_index == rhs.entity_index
                && entity_generation == rhs.entity_generation
                && template_id == rhs.template_id
                && part_row == rhs.part_row
                && meshlet_row == rhs.meshlet_row
                && geometry_id == rhs.geometry_id;
        }

        bool operator!=(const CullDiagnosticIdentity &rhs) const
        {
            return !(*this == rhs);
        }
    };

    struct CullDiagnosticDecision
    {
        CullDiagnosticIdentity identity;
        CullDiagnosticTemporalPhase temporal_phase =
            CullDiagnosticTemporalPhase::Reference;
        CullDiagnosticFilterStage filter_stage =
            CullDiagnosticFilterStage::S0Reference;
        CullDiagnosticOutcome outcome =
            CullDiagnosticOutcome::NotEvaluated;
        uint32_t first_reject_stage = 0;
        uint32_t hzb_mip = 0;
        uint32_t screen_texel_min_x = 0;
        uint32_t screen_texel_min_y = 0;
        uint32_t screen_texel_max_x = 0;
        uint32_t screen_texel_max_y = 0;
        float nearest_depth = 1.0f;
        float hzb_max_depth = 0.0f;
    };

    struct CullDiagnosticRequest
    {
        CullDiagnosticExecution execution =
            CullDiagnosticExecution::Cumulative;
        CullDiagnosticMode mode =
            CullDiagnosticMode::Reference;
        CullDiagnosticTemporalPhase temporal_phase =
            CullDiagnosticTemporalPhase::Reference;
        uint32_t stage_mask = 0u;
        uint32_t capture_point_mask = 0u;
        uint32_t fault_mask = 0u;
        uint32_t snapshot_world_id = 0;
        uint32_t snapshot_frame_serial = 0;
        uint32_t history_frame_serial = 0;
        uint32_t frame_limit = 0;
        uint32_t max_records = 0;

        void EnableStage(CullDiagnosticFilterStage stage)
        {
            stage_mask |= 1u << static_cast<uint32_t>(stage);
        }

        void EnableCapturePoint(CullDiagnosticCapturePoint point)
        {
            capture_point_mask |= 1u << static_cast<uint32_t>(point);
        }

        bool IsStageEnabled(CullDiagnosticFilterStage stage) const
        {
            return (stage_mask & (1u << static_cast<uint32_t>(stage))) != 0u;
        }

        bool IsCapturePointEnabled(CullDiagnosticCapturePoint point) const
        {
            return (capture_point_mask & (1u << static_cast<uint32_t>(point))) != 0u;
        }
    };

    struct CullDiagnosticSnapshot
    {
        CullDiagnosticStatus status =
            CullDiagnosticStatus::Queued;
        CullDiagnosticError error =
            CullDiagnosticError::None;
        uint64_t run_id = 0;
        uint64_t snapshot_id = 0;
        uint32_t source_world_id = 0;
        uint32_t source_frame_serial = 0;
        uint32_t history_frame_serial = 0;
        uint32_t candidate_count = 0;
        uint32_t early_count = 0;
        uint32_t residual_count = 0;
        uint32_t late_count = 0;
        uint32_t rejected_count = 0;
        uint32_t final_count = 0;
        uint32_t diagnostic_record_count = 0;
        uint32_t diagnostic_overflow_count = 0;
    };

    struct CullDiagnosticCaptureInfo
    {
        uint64_t resource_id = 0u;
        uint64_t request_id = 0u;
        uint64_t buffer_offset = 0u;
        uint64_t byte_count = 0u;
        uint32_t frame_serial = 0u;
        uint32_t record_capacity = 0u;
    };

    inline constexpr uint32_t CullDiagnosticStageMask(CullDiagnosticFilterStage stage)
    {
        return 1u << static_cast<uint32_t>(stage);
    }

    inline constexpr uint32_t CullDiagnosticCaptureMask(CullDiagnosticCapturePoint point)
    {
        return 1u << static_cast<uint32_t>(point);
    }

    inline constexpr uint32_t CullDiagnosticAllFilterStagesMask()
    {
        uint32_t result = 0u;
        for (uint32_t stage = 0u;
             stage <= static_cast<uint32_t>(CullDiagnosticFilterStage::S9Accumulated);
             ++stage)
        {
            result |= 1u << stage;
        }
        return result;
    }

    inline constexpr uint32_t CullDiagnosticAllCapturePointsMask()
    {
        uint32_t result = 0u;
        for (uint32_t point = 0u;
             point <= static_cast<uint32_t>(CullDiagnosticCapturePoint::T7HistoryPublish);
             ++point)
        {
            result |= 1u << point;
        }
        return result;
    }
}
