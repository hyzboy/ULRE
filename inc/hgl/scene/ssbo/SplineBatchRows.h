#pragma once

#include <hgl/CoreType.h>
#include <hgl/scene/ssbo/SplineRows.h>
#include <cmath>
#include <cstdint>

namespace hgl::scene::ssbo
{
    /// New Spline batch ABI (sc-sabi). Production still uses the old flat
    /// SplineGPUHeader + per-instance section layout until the atomic shader switch.
    constexpr uint32_t kSplineBatchVersion = 1u;
    constexpr uint32_t kSplineBatchHeaderBytes = 32u;
    constexpr uint32_t kSplineBatchHeaderAlign = 16u;
    constexpr uint32_t kSplineBatchInstanceBytes = 80u;
    constexpr uint32_t kSplineBatchInstanceAlign = 16u;
    constexpr uint32_t kSplineBatchInstanceTableOffset = kSplineBatchHeaderBytes;
    constexpr uint32_t kSplineBatchMaxInstances = 65535u;
    constexpr uint32_t kSplineCurvePoolCapacity = 4097u;   // row 0 sentinel + 4096 usable
    constexpr uint32_t kSplineCurveUsableRows = 4096u;
    constexpr uint32_t kSplineSectionPoolCapacity = 262145u; // row 0 sentinel + 262144 usable
    constexpr uint32_t kSplineSectionUsableRows = 262144u;
    constexpr uint32_t kSplineMaxSectionsPerCurve = 100000u;

    /// Header is the batch address itself. The instance table starts at offset 32.
    struct alignas(kSplineBatchHeaderAlign) SplineBatchHeader
    {
        uint32_t version = kSplineBatchVersion;
        uint32_t flags = 0u;
        uint32_t forward_axis = 0u;       ///< 0=X, 1=Y, 2=Z
        uint32_t instance_count = 0u;     ///< 1..65535; groupCountY, not section count
        float local_axis_min = 0.0f;
        float local_axis_max = 0.0f;
        float range_start = 0.0f;
        float range_end = 1.0f;
    };
    static_assert(sizeof(SplineBatchHeader) == kSplineBatchHeaderBytes,
                  "SplineBatchHeader must be 32 bytes");
    static_assert(alignof(SplineBatchHeader) == kSplineBatchHeaderAlign,
                  "SplineBatchHeader must be 16 B aligned");
    static_assert(offsetof(SplineBatchHeader, version) == 0u);
    static_assert(offsetof(SplineBatchHeader, forward_axis) == 8u);
    static_assert(offsetof(SplineBatchHeader, instance_count) == 12u);
    static_assert(offsetof(SplineBatchHeader, local_axis_min) == 16u);
    static_assert(offsetof(SplineBatchHeader, range_end) == 28u);

    /// One instance references a curve row and carries an optional local transform.
    /// local_to_batch is column-major mat4 at offset 16; reserved fields must be 0.
    struct alignas(kSplineBatchInstanceAlign) SplineBatchInstanceRow
    {
        uint32_t curve_row = 0u;
        uint32_t flags = 0u;
        uint32_t reserved0 = 0u;
        uint32_t reserved1 = 0u;
        float local_to_batch[16] = {
            1.0f, 0.0f, 0.0f, 0.0f,
            0.0f, 1.0f, 0.0f, 0.0f,
            0.0f, 0.0f, 1.0f, 0.0f,
            0.0f, 0.0f, 0.0f, 1.0f
        };
    };
    static_assert(sizeof(SplineBatchInstanceRow) == kSplineBatchInstanceBytes,
                  "SplineBatchInstanceRow must be 80 bytes");
    static_assert(alignof(SplineBatchInstanceRow) == kSplineBatchInstanceAlign,
                  "SplineBatchInstanceRow must be 16 B aligned");
    static_assert(offsetof(SplineBatchInstanceRow, curve_row) == 0u);
    static_assert(offsetof(SplineBatchInstanceRow, local_to_batch) == 16u);

    enum class SplineBatchLayoutError : uint8_t
    {
        Ok = 0,
        NullInput,
        VersionMismatch,
        UnsupportedFlags,
        InvalidForwardAxis,
        InvalidInstanceCount,
        InvalidAxisRange,
        InvalidDeformRange,
        InvalidCurveRow,
        InvalidInstanceRow,
        InstanceTableOverflow,
        IndexBeforeFirstInstance,
        IndexOutOfBatch,
    };

    inline bool IsFiniteSplineBatchValue(const float value) noexcept
    {
        return std::isfinite(value);
    }

    inline SplineBatchLayoutError ValidateSplineBatchHeader(const SplineBatchHeader &header) noexcept
    {
        if (header.version != kSplineBatchVersion)
            return SplineBatchLayoutError::VersionMismatch;
        if (header.flags != 0u)
            return SplineBatchLayoutError::UnsupportedFlags;
        if (header.forward_axis > 2u)
            return SplineBatchLayoutError::InvalidForwardAxis;
        if (header.instance_count == 0u || header.instance_count > kSplineBatchMaxInstances)
            return SplineBatchLayoutError::InvalidInstanceCount;
        if (!IsFiniteSplineBatchValue(header.local_axis_min)
            || !IsFiniteSplineBatchValue(header.local_axis_max)
            || !(header.local_axis_max > header.local_axis_min))
            return SplineBatchLayoutError::InvalidAxisRange;
        if (!IsFiniteSplineBatchValue(header.range_start)
            || !IsFiniteSplineBatchValue(header.range_end)
            || header.range_start < 0.0f || header.range_end > 1.0f
            || !(header.range_end > header.range_start))
            return SplineBatchLayoutError::InvalidDeformRange;
        return SplineBatchLayoutError::Ok;
    }

    inline SplineBatchLayoutError ValidateSplineBatchInstanceRow(const SplineBatchInstanceRow &row,
                                                                 const uint32_t instance_count) noexcept
    {
        if (row.curve_row == 0u || row.curve_row >= kSplineCurvePoolCapacity)
            return SplineBatchLayoutError::InvalidCurveRow;
        if (row.flags != 0u || row.reserved0 != 0u || row.reserved1 != 0u)
            return SplineBatchLayoutError::InvalidInstanceRow;
        for (uint32_t i = 0u; i < 16u; ++i)
        {
            if (!IsFiniteSplineBatchValue(row.local_to_batch[i]))
                return SplineBatchLayoutError::InvalidInstanceRow;
        }
        if (instance_count == 0u || instance_count > kSplineBatchMaxInstances)
            return SplineBatchLayoutError::InvalidInstanceCount;
        return SplineBatchLayoutError::Ok;
    }

    /// Checked byte size of header + instance table. Returns false on uint32/64 overflow.
    inline bool GetSplineBatchBytes(const uint32_t instance_count, uint64_t &out_bytes) noexcept
    {
        out_bytes = 0u;
        if (instance_count == 0u || instance_count > kSplineBatchMaxInstances)
            return false;
        const uint64_t bytes = static_cast<uint64_t>(kSplineBatchInstanceTableOffset)
            + static_cast<uint64_t>(instance_count) * static_cast<uint64_t>(kSplineBatchInstanceBytes);
        if (bytes > static_cast<uint64_t>(UINT32_MAX) || bytes < kSplineBatchHeaderBytes)
            return false;
        out_bytes = bytes;
        return true;
    }

    /// Instance table lookup uses the batch-local index = gl_InstanceIndex - first_instance.
    /// No second offset is added: the L2W index table lookup keeps absolute gl_InstanceIndex.
    inline bool ResolveSplineBatchInstanceIndex(const uint32_t global_instance_index,
                                                const uint32_t first_instance,
                                                const uint32_t instance_count,
                                                uint32_t &out_batch_index) noexcept
    {
        out_batch_index = 0u;
        if (global_instance_index < first_instance)
            return false;
        const uint32_t local = global_instance_index - first_instance;
        if (local >= instance_count)
            return false;
        out_batch_index = local;
        return true;
    }

    inline uint32_t ResolveSplineBatchL2WIndex(const uint32_t global_instance_index) noexcept
    {
        return global_instance_index;
    }
}
