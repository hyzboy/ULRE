#include <hgl/vk/buffer/RangeAllocator.h>
#include <limits>

namespace hgl::vk
{
    namespace
    {
        bool AlignUp(const VkDeviceSize value,
                     const VkDeviceSize alignment,
                     VkDeviceSize &out)
        {
            if (alignment == 0)
                return false;

            if (alignment == 1)
            {
                out = value;
                return true;
            }

            const VkDeviceSize rem = value % alignment;
            if (rem == 0)
            {
                out = value;
                return true;
            }

            const VkDeviceSize add = alignment - rem;
            if (value > (std::numeric_limits<VkDeviceSize>::max)() - add)
                return false;

            out = value + add;
            return true;
        }
    }

    bool RangeAllocator::Init(const VkDeviceSize capacity, const VkDeviceSize alignment)
    {
        if (capacity == 0 || alignment == 0)
            return false;

        capacity_ = capacity;
        alignment_ = alignment;
        allocated_ = 0;
        high_water_ = 0;
        free_spans_.Clear();
        active_spans_.Clear();

        RangeSpan all;
        all.offset = 0;
        all.size = capacity;
        free_spans_.Add(all);
        return true;
    }

    void RangeAllocator::Reset()
    {
        capacity_ = 0;
        alignment_ = 1;
        allocated_ = 0;
        high_water_ = 0;
        free_spans_.Clear();
        active_spans_.Clear();
    }

    bool RangeAllocator::AddFreeSpan(const VkDeviceSize offset, const VkDeviceSize size)
    {
        if (size == 0)
            return true;

        int insert_at = free_spans_.GetCount();
        for (int i = 0; i < free_spans_.GetCount(); ++i)
        {
            if (free_spans_[i].offset > offset)
            {
                insert_at = i;
                break;
            }
        }

        RangeSpan span;
        span.offset = offset;
        span.size = size;

        if (!free_spans_.Insert(insert_at, span))
            return false;

        // 合并相邻空闲段；活跃区间从不重叠，因此相邻空闲段合并不会吞掉活跃区。
        for (int i = 0; i < free_spans_.GetCount() - 1; )
        {
            RangeSpan &a = free_spans_[i];
            const RangeSpan &b = free_spans_[i + 1];
            const VkDeviceSize a_end = a.offset + a.size;

            if (a_end < b.offset)
            {
                ++i;
                continue;
            }

            if (b.offset > (std::numeric_limits<VkDeviceSize>::max)() - b.size)
                return false;

            const VkDeviceSize b_end = b.offset + b.size;
            if (b_end > a_end)
                a.size = b_end - a.offset;

            if (!free_spans_.Delete(i + 1, 1))
                return false;
        }

        return true;
    }

    bool RangeAllocator::Acquire(const VkDeviceSize bytes,
                                 VkDeviceSize &out_offset,
                                 VkDeviceSize &out_size)
    {
        out_offset = 0;
        out_size = 0;

        if (!IsInitialized() || bytes == 0)
            return false;

        if (bytes > capacity_)
            return false;

        int best = -1;
        VkDeviceSize best_aligned = 0;
        VkDeviceSize best_waste = (std::numeric_limits<VkDeviceSize>::max)();

        for (int i = 0; i < free_spans_.GetCount(); ++i)
        {
            const RangeSpan &span = free_spans_[i];
            VkDeviceSize aligned = 0;

            if (!AlignUp(span.offset, alignment_, aligned))
                continue;

            if (aligned < span.offset)
                continue;

            if (aligned > span.offset + span.size)
                continue;

            const VkDeviceSize avail = span.offset + span.size - aligned;
            if (avail < bytes)
                continue;

            const VkDeviceSize waste = avail - bytes;
            if (waste < best_waste)
            {
                best_waste = waste;
                best = i;
                best_aligned = aligned;
            }
        }

        if (best < 0)
            return false;

        // 预先保证空闲/活跃表容量，避免切分过程中因内部扩容留下半更新状态。
        if (!free_spans_.Reserve(free_spans_.GetCount() + 3)
         || !active_spans_.Reserve(active_spans_.GetCount() + 1))
            return false;

        const RangeSpan chosen = free_spans_[best];
        const VkDeviceSize chosen_end = chosen.offset + chosen.size;

        if (!free_spans_.Delete(best, 1))
            return false;

        RangeSpan active;
        active.offset = best_aligned;
        active.size = bytes;

        if (active_spans_.Add(active) < 0)
        {
            AddFreeSpan(chosen.offset, chosen.size);
            return false;
        }

        if (best_aligned > chosen.offset)
        {
            if (!AddFreeSpan(chosen.offset, best_aligned - chosen.offset))
            {
                active_spans_.Delete(active_spans_.GetCount() - 1, 1);
                AddFreeSpan(chosen.offset, chosen.size);
                return false;
            }
        }

        const VkDeviceSize tail_offset = best_aligned + bytes;
        if (tail_offset < chosen_end)
        {
            if (!AddFreeSpan(tail_offset, chosen_end - tail_offset))
            {
                active_spans_.Delete(active_spans_.GetCount() - 1, 1);
                // leading 已加入空闲表；重新加入完整原段会与其合并恢复。
                AddFreeSpan(chosen.offset, chosen.size);
                return false;
            }
        }

        allocated_ += bytes;
        if (best_aligned + bytes > high_water_)
            high_water_ = best_aligned + bytes;

        out_offset = best_aligned;
        out_size = bytes;
        return true;
    }

    bool RangeAllocator::Release(const VkDeviceSize offset, const VkDeviceSize size)
    {
        if (!IsInitialized() || size == 0)
            return false;

        for (int i = 0; i < active_spans_.GetCount(); ++i)
        {
            if (active_spans_[i].offset != offset || active_spans_[i].size != size)
                continue;

            if (!active_spans_.Delete(i, 1))
                return false;

            if (!AddFreeSpan(offset, size))
            {
                RangeSpan restored;
                restored.offset = offset;
                restored.size = size;
                active_spans_.Add(restored);
                return false;
            }

            if (allocated_ >= size)
                allocated_ -= size;
            else
                allocated_ = 0;
            return true;
        }

        return false;
    }

    bool RangeAllocator::IsAllocated(const VkDeviceSize offset, const VkDeviceSize size) const
    {
        for (int i = 0; i < active_spans_.GetCount(); ++i)
        {
            if (active_spans_[i].offset == offset && active_spans_[i].size == size)
                return true;
        }
        return false;
    }

    RangeAllocatorStats RangeAllocator::GetStats() const
    {
        RangeAllocatorStats stats;
        stats.capacity = capacity_;
        stats.allocated = allocated_;
        stats.free_bytes = (capacity_ >= allocated_) ? (capacity_ - allocated_) : 0;
        stats.active_ranges = static_cast<uint32_t>(active_spans_.GetCount());
        stats.free_spans = static_cast<uint32_t>(free_spans_.GetCount());

        for (int i = 0; i < free_spans_.GetCount(); ++i)
        {
            if (free_spans_[i].size > stats.largest_free)
                stats.largest_free = free_spans_[i].size;
        }
        return stats;
    }
}//namespace hgl::vk
