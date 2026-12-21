#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/type/RangeAllocator.h>
#include<hgl/type/ValueArray.h>
#include<hgl/sync/Mutex.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class Device;
    class PhysicalDevice;

    /**
     * 一块由 DeviceMemoryPool 持有的物理 VkDeviceMemory Chunk。
     * 内部用 hgl::RangeAllocator 以固定块粒度切分子分配区间。
     */
    struct DeviceMemoryPoolChunk
    {
        VkDeviceMemory      memory = VK_NULL_HANDLE;
        VkDeviceSize        size = 0;
        hgl::RangeAllocator allocator;

        void *              mapped_ptr = nullptr;   ///< 持久映射基址（仅 HOST_VISIBLE Chunk）
        bool                persistent_mapped = false;
        uint32_t            live_allocations = 0;
        void *              bucket = nullptr;       ///< 所属 Bucket（DeviceMemoryPool 私有类型）
    };

    struct DeviceMemoryPoolStats
    {
        uint64_t chunk_alloc_count = 0;      ///< 池向驱动发起的 Chunk vkAllocateMemory 次数
        uint64_t chunk_free_count = 0;       ///< 回收的 Chunk 次数
        uint64_t dedicated_alloc_count = 0;  ///< 直通独占 vkAllocateMemory 次数
        uint64_t sub_alloc_count = 0;        ///< 子分配总次数
        uint64_t sub_release_count = 0;      ///< 子分配归还总次数
        uint64_t pooled_bytes = 0;           ///< 当前池化子分配的逻辑字节总量
        uint32_t live_sub_allocations = 0;   ///< 当前存活子分配数
        uint32_t live_chunks = 0;            ///< 当前存活 Chunk 数
        uint32_t idle_chunks = 0;            ///< 当前完全空闲（可回收）Chunk 数
        uint32_t bucket_count = 0;           ///< 分桶数
    };

    /**
     * 轻量级 DeviceMemory 子分配池。
     *
     * - 按 (Kind::Buffer|Image, memoryTypeIndex, alloc_flags) 分桶，天然隔离
     *   bufferImageGranularity 与 BDA 分配标志；
     * - 复用 CMCore hgl::RangeAllocator 以固定 4096B 块切分 Chunk；
     * - HOST_VISIBLE Chunk 创建时持久化 vkMapMemory，避免同一 VkDeviceMemory 多次 Map；
     * - 大块或超大对齐请求直通独占 vkAllocateMemory，不进入池；
     * - 物理 VkDeviceMemory 的 TrackObject/UntrackObject 仅由本池在 Chunk
     *   创建/销毁时登记。
     */
    class DeviceMemoryPool
    {
    public:
        enum class Kind : uint8_t
        {
            Buffer = 0,
            Image  = 1,
        };

        static constexpr VkDeviceSize kDefaultChunkSize  = 32ull * 1024ull * 1024ull;
        static constexpr VkDeviceSize kBlockSize         = 4096ull;
        static constexpr VkDeviceSize kMaxPoolAllocSize  = 16ull * 1024ull * 1024ull;
        static constexpr VkDeviceSize kMaxPoolAlignment  = 64ull * 1024ull;
        static constexpr uint32_t     kFreeChunkKeep     = 1u;

    private:
        struct Bucket;

        Device *                    device = nullptr;
        VkDevice                    vk_device = VK_NULL_HANDLE;
        const PhysicalDevice *      physical_device = nullptr;
        VkDeviceSize                non_coherent_atom_size = 0;

        mutable hgl::Mutex          mutex;
        hgl::ValueArray<Bucket *>   buckets;
        DeviceMemoryPoolStats       stats;

        Bucket *            FindOrCreateBucket(Kind kind,uint32_t memory_type_index,VkMemoryAllocateFlags alloc_flags);
        DeviceMemoryPoolChunk * CreateChunk(Bucket *bucket,const ObjectNameBuilder &name,const std::source_location &loc);
        void                DestroyChunk(DeviceMemoryPoolChunk *chunk);
        DeviceMemory *      CreateDedicated(const VkMemoryRequirements &req,
                                            uint32_t memory_type_index,
                                            MemoryPropertyFlags properties,
                                            VkMemoryAllocateFlags alloc_flags,
                                            const ObjectNameBuilder &name,
                                            const std::source_location &loc);

    public:
        explicit DeviceMemoryPool(Device *dev);
        ~DeviceMemoryPool();

        DeviceMemory *      Allocate(const VkMemoryRequirements &req,
                                     uint32_t memory_type_index,
                                     MemoryPropertyFlags properties,
                                     VkMemoryAllocateFlags alloc_flags,
                                     Kind kind,
                                     const ObjectNameBuilder &name,
                                     const std::source_location &loc = std::source_location::current());

        void                ReleaseAllocation(DeviceMemoryPoolChunk *chunk,const hgl::RangeAllocation &allocation);
        DeviceMemoryPoolStats GetStats() const;
        void                Shutdown();
    };
}//namespace hgl::render::vulkan
