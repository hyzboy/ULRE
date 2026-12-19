#pragma once

#include<hgl/CoreType.h>
#include<hgl/common/RenderOptions.h>
#include<hgl/scene/ubo/ModelExpansionArena.h>

namespace hgl::ecs
{
    /// Pure capacity contract for one pass/view/batch submission. It performs
    /// no allocation; callers must reserve the returned ranges before writing
    /// GPU output and must fall back before suppressing real models.
    enum class ModelBatchReserveResult : uint8_t
    {
        Ok = 0,
        FallbackModel = 1,
        CapacityExceeded = 2,
    };

    struct ModelBatchOutputEnvelope
    {
        uint32_t max_instance_rows = ULRE_MAX_VISIBLE_ENTITIES;
        uint32_t max_l2w_rows = ULRE_MAX_VISIBLE_ENTITIES;
        uint32_t max_material_rows = ULRE_MAX_VISIBLE_ENTITIES;
        uint32_t max_custom_rows = ULRE_MAX_VISIBLE_ENTITIES;
        uint32_t max_indirect_rows_per_segment = 65535u;
    };

    struct ModelBatchOutputUsage
    {
        uint64_t instance_rows = 0u;
        uint64_t l2w_rows = 0u;
        uint64_t material_rows = 0u;
        uint64_t custom_rows = 0u;
        uint32_t segments = 0u;
    };

    struct ModelBatchOutputReservation
    {
        ModelBatchReserveResult result = ModelBatchReserveResult::CapacityExceeded;
        uint64_t model_row_count = 0u;
        uint64_t proxy_row_count = 0u;
        uint32_t segment_count = 0u;
        uint32_t rows_per_segment = 0u;
        bool model_drawable = false;
        bool proxy_drawable = false;
    };

    /// Reserve one batch's worst-case model expansion and proxy rows against
    /// the remaining per-pass budget. Any arithmetic overflow or unsupported
    /// per-instance expansion rejects the whole submission (never truncates).
    inline ModelBatchOutputReservation PlanModelBatchOutput(
        const uint32_t instance_count,
        const uint32_t parts_per_instance,
        const ModelBatchOutputEnvelope &limits,
        ModelBatchOutputUsage &inout_usage)
    {
        ModelBatchOutputReservation out{};
        if (instance_count == 0u || instance_count > hgl::scene::kModelExpansionBatchMatrixCapacity)
        {
            out.result = ModelBatchReserveResult::CapacityExceeded;
            return out;
        }
        if (parts_per_instance == 0u || parts_per_instance > ULRE_MAX_VISIBLE_ENTITIES
         || limits.max_indirect_rows_per_segment == 0u)
        {
            out.result = ModelBatchReserveResult::CapacityExceeded;
            return out;
        }
        const uint64_t rows = static_cast<uint64_t>(instance_count)
                            * static_cast<uint64_t>(parts_per_instance);
        const uint64_t proxy_rows = instance_count;
        if (rows > UINT64_MAX / 4u)
        {
            out.result = ModelBatchReserveResult::CapacityExceeded;
            return out;
        }
        const uint64_t remaining_rows = limits.max_instance_rows > inout_usage.instance_rows
            ? limits.max_instance_rows - inout_usage.instance_rows : 0u;
        if (rows > remaining_rows)
        {
            out.model_row_count = rows;
            out.proxy_row_count = proxy_rows;
            out.result = ModelBatchReserveResult::CapacityExceeded;
            return out;
        }
        const uint32_t segments = static_cast<uint32_t>(
            (proxy_rows + limits.max_indirect_rows_per_segment - 1u)
            / limits.max_indirect_rows_per_segment);
        const uint32_t rows_per_segment = proxy_rows < limits.max_indirect_rows_per_segment
            ? static_cast<uint32_t>(proxy_rows) : limits.max_indirect_rows_per_segment;
        if (segments == 0u || inout_usage.segments > UINT32_MAX - segments)
        {
            out.model_row_count = rows;
            out.proxy_row_count = proxy_rows;
            out.result = ModelBatchReserveResult::CapacityExceeded;
            return out;
        }
        inout_usage.instance_rows += rows;
        // Worst-case expanded model consumes one L2W/material/custom row per
        // instance×part; reject if any output stream cannot hold the model.
        if (rows > limits.max_l2w_rows - (inout_usage.l2w_rows < limits.max_l2w_rows ? inout_usage.l2w_rows : limits.max_l2w_rows)
         || rows > limits.max_material_rows - (inout_usage.material_rows < limits.max_material_rows ? inout_usage.material_rows : limits.max_material_rows)
         || rows > limits.max_custom_rows - (inout_usage.custom_rows < limits.max_custom_rows ? inout_usage.custom_rows : limits.max_custom_rows))
        {
            inout_usage.instance_rows -= rows;
            out.model_row_count = rows;
            out.proxy_row_count = proxy_rows;
            out.result = ModelBatchReserveResult::CapacityExceeded;
            return out;
        }
        inout_usage.l2w_rows += rows;
        inout_usage.material_rows += rows;
        inout_usage.custom_rows += rows;
        inout_usage.segments += segments;
        out.model_row_count = rows;
        out.proxy_row_count = proxy_rows;
        out.segment_count = segments;
        out.rows_per_segment = rows_per_segment;
        out.model_drawable = true;
        out.proxy_drawable = true;
        out.result = ModelBatchReserveResult::Ok;
        return out;
    }
}
