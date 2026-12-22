#pragma once

#include <hgl/type/ValueArray.h>
#include <hgl/render/contracts/PrimitiveType.h>

#include <cstdint>

namespace hgl::ecs
{
    namespace pass_prepare
    {
        inline constexpr uint32_t kBatchSliceRowAlignment = 4;
        enum class BatchRangeRejectReason : uint8_t
        {
            None = 0,
            BatchCapacityExceeded,
            BucketCapacityExceeded,
            SliceCapacityOverflow,
            ArenaCapacityExceeded,
        };

        struct BatchRangePlan
        {
            bool accepted = false;
            BatchRangeRejectReason reject_reason = BatchRangeRejectReason::None;
            uint32_t bucket_first = 0u;
            uint32_t bucket_count = 0u;
            uint32_t inst_base = 0u;
            uint32_t inst_rows = 0u;
            uint32_t next_batch_index = 0u;
        };

        inline bool CanBeginBatchRange(
            const uint32_t next_batch_index,
            const uint32_t max_batches) noexcept
        {
            return next_batch_index < max_batches;
        }

        inline bool AlignBatchSliceCapacity(
            const uint32_t capacity,
            const uint32_t alignment,
            uint32_t &out_aligned) noexcept
        {
            if (alignment == 0u || (alignment & (alignment - 1u)) != 0u)
                return false;
            if (capacity > UINT32_MAX - (alignment - 1u))
                return false;
            out_aligned = (capacity + (alignment - 1u)) & ~(alignment - 1u);
            return true;
        }

        template<typename CapacityLookup>
        inline BatchRangePlan PlanBatchRangeWithLookup(
            const uint32_t next_batch_index,
            const uint32_t bucket_count,
            const CapacityLookup &capacity_at,
            const uint32_t row_cursor,
            const uint32_t sector_begin,
            const uint32_t sector_end,
            const uint32_t max_batches,
            const uint32_t row_alignment = kBatchSliceRowAlignment) noexcept
        {
            BatchRangePlan out{};
            out.bucket_first = next_batch_index;
            out.bucket_count = bucket_count;
            out.inst_base = row_cursor;
            out.next_batch_index = next_batch_index;

            if (!CanBeginBatchRange(next_batch_index, max_batches))
            {
                out.reject_reason = BatchRangeRejectReason::BatchCapacityExceeded;
                return out;
            }
            if (bucket_count > max_batches - next_batch_index)
            {
                out.reject_reason = BatchRangeRejectReason::BucketCapacityExceeded;
                return out;
            }

            uint32_t need_rows = 0u;
            for (uint32_t i = 0u; i < bucket_count; ++i)
            {
                uint32_t aligned = 0u;
                if (!AlignBatchSliceCapacity(
                        capacity_at(i), row_alignment, aligned))
                {
                    out.reject_reason = BatchRangeRejectReason::SliceCapacityOverflow;
                    return out;
                }
                if (need_rows > UINT32_MAX - aligned)
                {
                    out.reject_reason = BatchRangeRejectReason::SliceCapacityOverflow;
                    return out;
                }
                need_rows += aligned;
            }

            if (row_cursor < sector_begin
             || row_cursor > sector_end
             || need_rows > sector_end - row_cursor)
            {
                out.reject_reason = BatchRangeRejectReason::ArenaCapacityExceeded;
                return out;
            }

            out.accepted = true;
            out.inst_rows = need_rows;
            out.next_batch_index = next_batch_index + bucket_count;
            return out;
        }

        inline BatchRangePlan PlanBatchRange(
            const uint32_t next_batch_index,
            const uint32_t bucket_count,
            const uint32_t *bucket_capacities,
            const int capacity_count,
            const uint32_t row_cursor,
            const uint32_t sector_begin,
            const uint32_t sector_end,
            const uint32_t max_batches,
            const uint32_t row_alignment = kBatchSliceRowAlignment) noexcept
        {
            if (capacity_count < 0
             || (bucket_count > 0u && !bucket_capacities)
             || (capacity_count >= 0
                 && static_cast<uint32_t>(capacity_count) < bucket_count))
            {
                BatchRangePlan out{};
                out.bucket_first = next_batch_index;
                out.bucket_count = bucket_count;
                out.inst_base = row_cursor;
                out.next_batch_index = next_batch_index;
                out.reject_reason = BatchRangeRejectReason::BucketCapacityExceeded;
                return out;
            }

            return PlanBatchRangeWithLookup(
                next_batch_index, bucket_count,
                [bucket_capacities](const uint32_t index)
                {
                    return bucket_capacities[index];
                },
                row_cursor, sector_begin, sector_end, max_batches, row_alignment);
        }

        struct BatchTemplateGroupKey
        {
            uint32_t template_id = 0u;
            uint32_t shading_group = 0u;
            uint32_t group_table_offset = 0u;
            ::hgl::render::PrimitiveType primitive_type =
                ::hgl::render::PrimitiveType::Triangles;
        };

        inline bool operator==(
            const BatchTemplateGroupKey &lhs,
            const BatchTemplateGroupKey &rhs) noexcept
        {
            return lhs.template_id == rhs.template_id
                && lhs.shading_group == rhs.shading_group
                && lhs.group_table_offset == rhs.group_table_offset
                && lhs.primitive_type == rhs.primitive_type;
        }

        inline uint64_t MakeTemplateGroupRouteKey(
            const uint32_t template_id,
            const bool uses_instance_material,
            const uint32_t batch_index) noexcept
        {
            return (static_cast<uint64_t>(template_id) << 32u)
                | (uses_instance_material ? batch_index : 0u);
        }

        template<typename Group, typename GetKey>
        inline uint32_t FindBatchGroupIndex(
            const ValueArray<Group> &groups,
            const BatchTemplateGroupKey &key,
            const GetKey &get_key) noexcept
        {
            const int count = groups.GetCount();
            for (int i = 0; i < count; ++i)
            {
                if (get_key(groups[i]) == key)
                    return static_cast<uint32_t>(i);
            }
            return UINT32_MAX;
        }

        template<typename Entry, typename GetKey, typename Equal>
        inline uint32_t FindOrAppendBatchPlan(
            ValueArray<Entry> &entries,
            const Entry &candidate,
            const GetKey &get_key,
            const Equal &equal)
        {
            const int count = entries.GetCount();
            for (int i = 0; i < count; ++i)
            {
                if (equal(get_key(entries[i]), get_key(candidate)))
                    return static_cast<uint32_t>(i);
            }

            const uint32_t index = static_cast<uint32_t>(count);
            entries.Add(candidate);
            return index;
        }
    }//namespace pass_prepare
}//namespace hgl::ecs

