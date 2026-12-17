#include <hgl/vk/buffer/RangeAllocator.h>
#include <hgl/sync/Atomic.h>
#include <limits>

namespace hgl::vk
{
    namespace
    {
        hgl::atom<uint64_t> g_next_range_allocator_id{0};

        uint64_t NextRangeAllocatorId()
        {
            const uint64_t id = g_next_range_allocator_id.fetch_add(1) + 1;
            return id != 0 ? id : 1;
        }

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

    RangeAllocator::RangeAllocator():owner_id_(NextRangeAllocatorId()){}

    bool RangeAllocator::Init(const VkDeviceSize capacity, const VkDeviceSize alignment)
    {
        if (capacity == 0 || alignment == 0)
            return false;

        capacity_ = capacity;
        alignment_ = alignment;
        allocated_ = 0;
        high_water_ = 0;
        free_spans_.Clear();
        active_allocations_.Clear();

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
        active_allocations_.Clear();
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

    bool RangeAllocator::Acquire(const VkDeviceSize size,
                                 RangeAllocation &out_allocation)
    {
        out_allocation = RangeAllocation();

        if (!IsInitialized() || size == 0)
            return false;

        if (size > capacity_)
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
            if (avail < size)
                continue;

            const VkDeviceSize waste = avail - size;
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
         || !active_allocations_.Reserve(active_allocations_.GetCount() + 1))
            return false;

        const RangeSpan chosen = free_spans_[best];
        const VkDeviceSize chosen_end = chosen.offset + chosen.size;

        if (!free_spans_.Delete(best, 1))
            return false;

        RangeAllocation allocation;
        allocation.offset_ = best_aligned;
        allocation.size_ = size;
        allocation.owner_ = owner_id_;
        allocation.generation_ = ++next_generation_;
        if (allocation.generation_ == 0)
            allocation.generation_ = ++next_generation_;

        if (active_allocations_.Add(allocation) < 0)
        {
            AddFreeSpan(chosen.offset, chosen.size);
            return false;
        }

        if (best_aligned > chosen.offset)
        {
            if (!AddFreeSpan(chosen.offset, best_aligned - chosen.offset))
            {
                active_allocations_.Delete(active_allocations_.GetCount() - 1, 1);
                AddFreeSpan(chosen.offset, chosen.size);
                return false;
            }
        }

        const VkDeviceSize tail_offset = best_aligned + size;
        if (tail_offset < chosen_end)
        {
            if (!AddFreeSpan(tail_offset, chosen_end - tail_offset))
            {
                active_allocations_.Delete(active_allocations_.GetCount() - 1, 1);
                // leading 已加入空闲表；重新加入完整原段会与其合并恢复。
                AddFreeSpan(chosen.offset, chosen.size);
                return false;
            }
        }

        allocated_ += size;
        if (best_aligned + size > high_water_)
            high_water_ = best_aligned + size;

        out_allocation = allocation;
        return true;
    }

    bool RangeAllocator::Acquire(const VkDeviceSize size,
                                 VkDeviceSize &out_offset,
                                 VkDeviceSize &out_size)
    {
        RangeAllocation allocation;
        if (!Acquire(size, allocation))
        {
            out_offset = 0;
            out_size = 0;
            return false;
        }

        out_offset = allocation.GetOffset();
        out_size = allocation.GetSize();
        return true;
    }

    bool RangeAllocator::Release(const RangeAllocation &allocation)
    {
        if (!IsInitialized() || !allocation.IsValid() || allocation.owner_ != owner_id_)
            return false;

        // 以值持有待归还记录：删除活跃项可能移动其所在存储，不能继续引用入参别名。
        const RangeAllocation target = allocation;

        for (int i = 0; i < active_allocations_.GetCount(); ++i)
        {
            const RangeAllocation &active = active_allocations_[i];
            if (active.generation_ != target.generation_ ||
                active.offset_ != target.offset_ ||
                active.size_ != target.size_)
                continue;

            if (!active_allocations_.Delete(i, 1))
                return false;

            if (!AddFreeSpan(target.offset_, target.size_))
            {
                active_allocations_.Add(target);
                return false;
            }

            if (allocated_ >= target.size_)
                allocated_ -= target.size_;
            else
                allocated_ = 0;
            return true;
        }

        return false;
    }

    bool RangeAllocator::Release(const VkDeviceSize offset, const VkDeviceSize size)
    {
        if (!IsInitialized() || size == 0)
            return false;

        for (int i = 0; i < active_allocations_.GetCount(); ++i)
        {
            const RangeAllocation active = active_allocations_[i];
            if (active.offset_ == offset && active.size_ == size)
                return Release(active);
        }
        return false;
    }

    bool RangeAllocator::IsAllocated(const RangeAllocation &allocation) const
    {
        if (!allocation.IsValid() || allocation.owner_ != owner_id_)
            return false;

        for (int i = 0; i < active_allocations_.GetCount(); ++i)
        {
            const RangeAllocation &active = active_allocations_[i];
            if (active.generation_ == allocation.generation_ &&
                active.offset_ == allocation.offset_ &&
                active.size_ == allocation.size_)
                return true;
        }
        return false;
    }

    bool RangeAllocator::IsAllocated(const VkDeviceSize offset, const VkDeviceSize size) const
    {
        for (int i = 0; i < active_allocations_.GetCount(); ++i)
        {
            const RangeAllocation &active = active_allocations_[i];
            if (active.offset_ == offset && active.size_ == size)
                return true;
        }
        return false;
    }

    RangeAllocatorStats RangeAllocator::GetStats() const
    {
        RangeAllocatorStats stats;
        stats.capacity = capacity_;
        stats.allocated = allocated_;
        stats.free_units = (capacity_ >= allocated_) ? (capacity_ - allocated_) : 0;
        stats.active_ranges = static_cast<uint32_t>(active_allocations_.GetCount());
        stats.free_spans = static_cast<uint32_t>(free_spans_.GetCount());

        for (int i = 0; i < free_spans_.GetCount(); ++i)
        {
            if (free_spans_[i].size > stats.largest_free)
                stats.largest_free = free_spans_[i].size;
        }
        return stats;
    }
}//namespace hgl::vk
