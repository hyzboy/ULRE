#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/ValueArray.h>
#include <hgl/vk/VkContractAliases.h>

namespace hgl::vk
{
    /// 连续字节区间描述（offset 相对所属 Block 起始）。
    struct RangeSpan
    {
        VkDeviceSize offset = 0;
        VkDeviceSize size   = 0;
    };

    struct RangeAllocatorStats
    {
        VkDeviceSize capacity        = 0;
        VkDeviceSize allocated       = 0;
        VkDeviceSize free_bytes      = 0;
        VkDeviceSize largest_free    = 0;
        uint32_t     active_ranges   = 0;
        uint32_t     free_spans      = 0;
    };

    /**
     * 纯 CPU 的对齐连续区间分配器。
     *
     * 只处理 offset/size 的分配、对齐、切分与相邻空闲区合并；不持有 Vulkan 资源，
     * 不包含任何用途证据或完成时钟语义。BufferRangePool 在 Block 内使用它，
     * 其它模块也可以独立复用。
     */
    class RangeAllocator
    {
        VkDeviceSize capacity_ = 0;
        VkDeviceSize alignment_ = 1;
        VkDeviceSize allocated_ = 0;
        VkDeviceSize high_water_ = 0;

        ValueArray<RangeSpan> free_spans_;
        ValueArray<RangeSpan> active_spans_;

        bool AddFreeSpan(const VkDeviceSize offset, const VkDeviceSize size);

    public:
        RangeAllocator() = default;

        bool Init(const VkDeviceSize capacity, const VkDeviceSize alignment);
        void Reset();

        bool Acquire(const VkDeviceSize bytes,
                     VkDeviceSize &out_offset,
                     VkDeviceSize &out_size);
        bool Release(const VkDeviceSize offset, const VkDeviceSize size);

        bool IsAllocated(const VkDeviceSize offset, const VkDeviceSize size) const;
        bool IsInitialized() const { return capacity_ != 0 && alignment_ != 0; }

        VkDeviceSize GetCapacity() const { return capacity_; }
        VkDeviceSize GetAlignment() const { return alignment_; }
        VkDeviceSize GetHighWaterMark() const { return high_water_; }
        RangeAllocatorStats GetStats() const;
    };
}//namespace hgl::vk
