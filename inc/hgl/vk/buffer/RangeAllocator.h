#pragma once

#include <hgl/CoreType.h>
#include <hgl/type/ValueArray.h>
#include <hgl/vk/VkContractAliases.h>

namespace hgl::vk
{
    /// 连续逻辑区间描述（offset 相对所属 Block 起始；单位由使用者约定，例如字节或元素）。
    struct RangeSpan
    {
        VkDeviceSize offset = 0;
        VkDeviceSize size   = 0;
    };

    /**
     * 一次成功申请的身份句柄。
     *
     * 除区间位置外还携带分配器与代际身份：区间释放后在同一位置重新分配不会让旧句柄
     * 命中新占用；Reset 或 Init 也不会复活已失效句柄。句柄只证明分配归属，不表达
     * GPU 是否仍在使用，生命周期延迟由调用方自己的退休协调层负责。
     */
    class RangeAllocation
    {
        friend class RangeAllocator;

        VkDeviceSize offset_     = 0;
        VkDeviceSize size_       = 0;
        uint64_t     owner_      = 0;
        uint64_t     generation_ = 0;

    public:
        bool IsValid() const noexcept
        {
            return owner_ != 0 && generation_ != 0 && size_ != 0;
        }

        VkDeviceSize GetOffset() const noexcept { return offset_; }
        VkDeviceSize GetSize() const noexcept { return size_; }
    };

    struct RangeAllocatorStats
    {
        VkDeviceSize capacity        = 0;
        VkDeviceSize allocated       = 0;
        VkDeviceSize free_units      = 0;
        VkDeviceSize largest_free    = 0;
        uint32_t     active_ranges   = 0;
        uint32_t     free_spans      = 0;
    };

    /**
     * 纯 CPU 的对齐连续逻辑区间分配器。
     *
     * 只处理 offset/size 的分配、对齐、切分、相邻空闲区合并与占用统计。单位是调用方
     * 约定的逻辑单位（BufferRangePool 用字节，VertexDataManager 用顶点/索引元素数），
     * 本类不解释单位。它不持有 Vulkan 资源，不包含用途证据或完成时钟语义。
     *
     * 原 (offset,size) 接口供已有调用方使用；新消费者应使用 RangeAllocation 句柄，
     * 避免旧引用在区间复用后误释放新分配。RangeAllocator 不可复制/移动，句柄与实例绑定。
     */
    class RangeAllocator
    {
        VkDeviceSize capacity_ = 0;
        VkDeviceSize alignment_ = 1;
        VkDeviceSize allocated_ = 0;
        VkDeviceSize high_water_ = 0;

        ValueArray<RangeSpan> free_spans_;
        ValueArray<RangeAllocation> active_allocations_;

        uint64_t owner_id_ = 0;
        uint64_t next_generation_ = 0;

        bool AddFreeSpan(const VkDeviceSize offset, const VkDeviceSize size);

    public:
        RangeAllocator();
        ~RangeAllocator() = default;

        RangeAllocator(const RangeAllocator &) = delete;
        RangeAllocator &operator=(const RangeAllocator &) = delete;
        RangeAllocator(RangeAllocator &&) = delete;
        RangeAllocator &operator=(RangeAllocator &&) = delete;

        bool Init(const VkDeviceSize capacity, const VkDeviceSize alignment);
        void Reset();

        bool Acquire(const VkDeviceSize size,
                     RangeAllocation &out_allocation);
        bool Release(const RangeAllocation &allocation);

        bool Acquire(const VkDeviceSize size,
                     VkDeviceSize &out_offset,
                     VkDeviceSize &out_size);
        bool Release(const VkDeviceSize offset, const VkDeviceSize size);

        bool IsAllocated(const RangeAllocation &allocation) const;
        bool IsAllocated(const VkDeviceSize offset, const VkDeviceSize size) const;
        bool IsInitialized() const { return capacity_ != 0 && alignment_ != 0; }

        VkDeviceSize GetCapacity() const { return capacity_; }
        VkDeviceSize GetAlignment() const { return alignment_; }
        VkDeviceSize GetHighWaterMark() const { return high_water_; }
        RangeAllocatorStats GetStats() const;
    };
}//namespace hgl::vk
