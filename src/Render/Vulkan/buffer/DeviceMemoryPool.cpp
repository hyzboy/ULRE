#include<hgl/render/vulkan/buffer/DeviceMemoryPool.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::vulkan
{
    struct DeviceMemoryPool::Bucket
    {
        Kind                    kind = Kind::Buffer;
        uint32_t                memory_type_index = 0;
        VkMemoryAllocateFlags   alloc_flags = 0;
        ValueArray<DeviceMemoryPoolChunk *> chunks;
    };

    DeviceMemoryPool::DeviceMemoryPool(Device *dev)
    {
        device = dev;

        if(device)
        {
            DeviceRuntimeState *attr = device->GetDevAttr();
            if(attr)
            {
                vk_device = attr->device;
                physical_device = attr->physical_device;
            }
        }

        if(physical_device)
            non_coherent_atom_size = physical_device->GetLimits().nonCoherentAtomSize;
        if(non_coherent_atom_size == 0)
            non_coherent_atom_size = 1;
    }

    DeviceMemoryPool::~DeviceMemoryPool()
    {
        Shutdown();
    }

    DeviceMemoryPool::Bucket *DeviceMemoryPool::FindOrCreateBucket(Kind kind,uint32_t memory_type_index,VkMemoryAllocateFlags alloc_flags)
    {
        const int count = buckets.GetCount();
        for(int i=0;i<count;++i)
        {
            Bucket *bucket = buckets[i];
            if(bucket
               && bucket->kind == kind
               && bucket->memory_type_index == memory_type_index
               && bucket->alloc_flags == alloc_flags)
                return bucket;
        }

        Bucket *bucket = new Bucket;
        bucket->kind = kind;
        bucket->memory_type_index = memory_type_index;
        bucket->alloc_flags = alloc_flags;
        buckets.Add(bucket);
        return bucket;
    }

    DeviceMemoryPoolChunk *DeviceMemoryPool::CreateChunk(Bucket *bucket,const ObjectNameBuilder &name,const std::source_location &loc)
    {
        if(!bucket || !device || vk_device == VK_NULL_HANDLE)
            return nullptr;

        const VkDeviceSize chunk_size = kDefaultChunkSize;
        const int block_count = static_cast<int>(chunk_size / kBlockSize);

        DeviceMemoryPoolChunk *chunk = new DeviceMemoryPoolChunk;
        chunk->size = chunk_size;
        chunk->bucket = bucket;

        if(!chunk->allocator.Initialize(static_cast<uint64>(block_count),1))
        {
            delete chunk;
            return nullptr;
        }

        MemoryAllocateInfo alloc_info(bucket->memory_type_index,chunk_size);
        VkMemoryAllocateFlagsInfo alloc_flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};

        if(bucket->alloc_flags)
        {
            alloc_flags_info.flags = bucket->alloc_flags;
            alloc_info.pNext = &alloc_flags_info;
        }

        VkDeviceMemory memory = VK_NULL_HANDLE;
        if(vkAllocateMemory(vk_device,&alloc_info,nullptr,&memory)!=VK_SUCCESS)
        {
            delete chunk;
            return nullptr;
        }

        chunk->memory = memory;

        const VkPhysicalDeviceMemoryProperties &mem_props = physical_device->GetMemoryProperties();
        bool host_visible = false;
        if(bucket->memory_type_index < mem_props.memoryTypeCount)
            host_visible = (mem_props.memoryTypes[bucket->memory_type_index].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;

        if(host_visible)
        {
            void *mapped = nullptr;
            if(vkMapMemory(vk_device,memory,0,chunk_size,0,&mapped)!=VK_SUCCESS)
            {
                vkFreeMemory(vk_device,memory,nullptr);
                delete chunk;
                return nullptr;
            }

            chunk->mapped_ptr = mapped;
            chunk->persistent_mapped = true;
        }

        AnsiString chunk_name("MemoryPool.Chunk");
        if(name.base_name[0] != '\0')
        {
            chunk_name += ":";
            chunk_name += name.base_name;
        }

        device->TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,
                            (uint64_t)(uintptr_t)memory,
                            ObjectNameBuilder(chunk_name),
                            loc);

        ++stats.chunk_alloc_count;
        bucket->chunks.Add(chunk);
        return chunk;
    }

    void DeviceMemoryPool::DestroyChunk(DeviceMemoryPoolChunk *chunk)
    {
        if(!chunk)
            return;

        if(device && chunk->memory != VK_NULL_HANDLE)
            device->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,(uint64_t)(uintptr_t)chunk->memory);

        if(vk_device != VK_NULL_HANDLE && chunk->memory != VK_NULL_HANDLE)
        {
            if(chunk->persistent_mapped)
            {
                vkUnmapMemory(vk_device,chunk->memory);
                chunk->persistent_mapped = false;
                chunk->mapped_ptr = nullptr;
            }

            vkFreeMemory(vk_device,chunk->memory,nullptr);
            chunk->memory = VK_NULL_HANDLE;
        }

        delete chunk;
    }

    DeviceMemory *DeviceMemoryPool::CreateDedicated(const VkMemoryRequirements &req,
                                                    uint32_t memory_type_index,
                                                    MemoryPropertyFlags properties,
                                                    VkMemoryAllocateFlags alloc_flags,
                                                    const ObjectNameBuilder &name,
                                                    const std::source_location &loc)
    {
        if(!device || vk_device == VK_NULL_HANDLE)
            return nullptr;

        MemoryAllocateInfo alloc_info(memory_type_index,req.size);

        VkMemoryAllocateFlagsInfo alloc_flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};

        if(alloc_flags)
        {
            alloc_flags_info.flags = alloc_flags;
            alloc_info.pNext = &alloc_flags_info;
        }

        VkDeviceMemory memory = VK_NULL_HANDLE;

        if(vkAllocateMemory(vk_device,&alloc_info,nullptr,&memory)!=VK_SUCCESS)
            return nullptr;

        DeviceMemory *result = new DeviceMemory(vk_device,memory,req,memory_type_index,properties.ToMask(),non_coherent_atom_size);
        device->TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY,(uint64_t)(uintptr_t)memory,name,loc);

        {
            MutexLock lock(&mutex);
            ++stats.dedicated_alloc_count;
        }

        return result;
    }

    DeviceMemory *DeviceMemoryPool::Allocate(const VkMemoryRequirements &req,
                                             uint32_t memory_type_index,
                                             MemoryPropertyFlags properties,
                                             VkMemoryAllocateFlags alloc_flags,
                                             Kind kind,
                                             const ObjectNameBuilder &name,
                                             const std::source_location &loc)
    {
        if(!device || vk_device == VK_NULL_HANDLE || !physical_device || req.size == 0)
            return nullptr;

        if(req.size > kMaxPoolAllocSize || req.alignment > kMaxPoolAlignment)
            return CreateDedicated(req,memory_type_index,properties,alloc_flags,name,loc);

        const VkPhysicalDeviceMemoryProperties &mem_props = physical_device->GetMemoryProperties();
        bool host_visible = false;
        if(memory_type_index < mem_props.memoryTypeCount)
            host_visible = (mem_props.memoryTypes[memory_type_index].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) != 0;

        VkDeviceSize align = req.alignment > 1 ? req.alignment : 1;
        if(host_visible && align < non_coherent_atom_size)
            align = non_coherent_atom_size;

        if(align > kMaxPoolAlignment)
            return CreateDedicated(req,memory_type_index,properties,alloc_flags,name,loc);

        // HOST_VISIBLE 子分配按 nonCoherentAtomSize 向上取整占用空间与对齐，
        // 确保 Flush/InvalidateMapped 的原子区间不会越界到相邻子分配。
        const VkDeviceSize occupied_size = host_visible ? hgl_align(req.size,non_coherent_atom_size) : req.size;
        const VkDeviceSize total_bytes = occupied_size + (align - 1);
        const uint64_t blocks_needed = (total_bytes + kBlockSize - 1) / kBlockSize;

        if(blocks_needed == 0 || blocks_needed > 0x7FFFFFFFULL)
            return CreateDedicated(req,memory_type_index,properties,alloc_flags,name,loc);

        const int blocks = static_cast<int>(blocks_needed);

        DeviceMemory *result = nullptr;

        mutex.Lock();

        Bucket *bucket = FindOrCreateBucket(kind,memory_type_index,alloc_flags);
        if(bucket)
        {
            const int chunk_count = bucket->chunks.GetCount();

            for(int i=0;i<chunk_count && !result;++i)
            {
                DeviceMemoryPoolChunk *chunk = bucket->chunks[i];
                if(!chunk)
                    continue;

                hgl::RangeAllocation allocation;
                if(!chunk->allocator.AcquireRange(static_cast<uint64>(blocks),allocation))
                    continue;

                const VkDeviceSize chunk_offset = static_cast<VkDeviceSize>(allocation.GetOffset()) * kBlockSize;
                const VkDeviceSize bind_offset = hgl_align(chunk_offset,align);

                if(bind_offset + req.size > chunk->size)
                {
                    chunk->allocator.ReleaseRange(allocation);
                    continue;
                }

                void *persistent_base = chunk->mapped_ptr
                    ? static_cast<void *>(static_cast<char *>(chunk->mapped_ptr) + bind_offset)
                    : nullptr;

                result = new DeviceMemory(vk_device,
                                          chunk->memory,
                                          bind_offset,
                                          chunk->size,
                                          persistent_base,
                                          req,
                                          memory_type_index,
                                          properties.ToMask(),
                                          non_coherent_atom_size,
                                          this,
                                          chunk,
                                          allocation);

                ++chunk->live_allocations;
                ++stats.sub_alloc_count;
                ++stats.live_sub_allocations;
                stats.pooled_bytes += req.size;
            }

            if(!result)
            {
                DeviceMemoryPoolChunk *chunk = CreateChunk(bucket,name,loc);
                if(chunk)
                {
                    hgl::RangeAllocation allocation;
                    if(chunk->allocator.AcquireRange(static_cast<uint64>(blocks),allocation))
                    {
                        const VkDeviceSize chunk_offset = static_cast<VkDeviceSize>(allocation.GetOffset()) * kBlockSize;
                        const VkDeviceSize bind_offset = hgl_align(chunk_offset,align);

                        if(bind_offset + req.size <= chunk->size)
                        {
                            void *persistent_base = chunk->mapped_ptr
                                ? static_cast<void *>(static_cast<char *>(chunk->mapped_ptr) + bind_offset)
                                : nullptr;

                            result = new DeviceMemory(vk_device,
                                                      chunk->memory,
                                                      bind_offset,
                                                      chunk->size,
                                                      persistent_base,
                                                      req,
                                                      memory_type_index,
                                                      properties.ToMask(),
                                                      non_coherent_atom_size,
                                                      this,
                                                      chunk,
                                                      allocation);

                            ++chunk->live_allocations;
                            ++stats.sub_alloc_count;
                            ++stats.live_sub_allocations;
                            stats.pooled_bytes += req.size;
                        }
                        else
                        {
                            chunk->allocator.ReleaseRange(allocation);
                        }
                    }

                    if(!result)
                    {
                        for(int i=0;i<bucket->chunks.GetCount();++i)
                        {
                            if(bucket->chunks[i] == chunk)
                            {
                                bucket->chunks.Delete(i);
                                break;
                            }
                        }

                        DestroyChunk(chunk);
                    }
                }
            }
        }

        mutex.Unlock();

        if(!result)
            return CreateDedicated(req,memory_type_index,properties,alloc_flags,name,loc);

        return result;
    }

    void DeviceMemoryPool::ReleaseAllocation(DeviceMemoryPoolChunk *chunk,const hgl::RangeAllocation &allocation)
    {
        if(!chunk || !allocation.IsValid())
            return;

        MutexLock lock(&mutex);

        if(!chunk->allocator.ReleaseRange(allocation))
            return;

        if(chunk->live_allocations > 0)
            --chunk->live_allocations;

        if(stats.live_sub_allocations > 0)
            --stats.live_sub_allocations;

        ++stats.sub_release_count;

        if(chunk->live_allocations == 0
           && chunk->allocator.GetAllocatorStats().active_ranges == 0
           && chunk->allocator.GetAllocatorStats().free_units == chunk->allocator.GetAllocatorStats().capacity)
        {
            Bucket *bucket = static_cast<Bucket *>(chunk->bucket);
            if(bucket)
            {
                uint32_t idle_chunks = 0;
                int chunk_index = -1;

                for(int i=0;i<bucket->chunks.GetCount();++i)
                {
                    if(bucket->chunks[i] == chunk)
                        chunk_index = i;

                    if(bucket->chunks[i] && bucket->chunks[i]->live_allocations == 0)
                        ++idle_chunks;
                }

                if(chunk_index >= 0 && idle_chunks > kFreeChunkKeep)
                {
                    bucket->chunks.Delete(chunk_index);
                    ++stats.chunk_free_count;
                    DestroyChunk(chunk);
                }
            }
        }
    }

    DeviceMemoryPoolStats DeviceMemoryPool::GetStats() const
    {
        MutexLock lock(&mutex);

        DeviceMemoryPoolStats result = stats;
        result.bucket_count = static_cast<uint32_t>(buckets.GetCount());
        result.live_chunks = 0;
        result.idle_chunks = 0;

        for(int i=0;i<buckets.GetCount();++i)
        {
            Bucket *bucket = buckets[i];
            if(!bucket)
                continue;

            for(int j=0;j<bucket->chunks.GetCount();++j)
            {
                DeviceMemoryPoolChunk *chunk = bucket->chunks[j];
                if(!chunk)
                    continue;

                ++result.live_chunks;
                if(chunk->live_allocations == 0)
                    ++result.idle_chunks;
            }
        }

        return result;
    }

    void DeviceMemoryPool::Shutdown()
    {
        MutexLock lock(&mutex);

        for(int i=0;i<buckets.GetCount();++i)
        {
            Bucket *bucket = buckets[i];
            if(!bucket)
                continue;

            for(int j=0;j<bucket->chunks.GetCount();++j)
            {
                DeviceMemoryPoolChunk *chunk = bucket->chunks[j];
                if(!chunk)
                    continue;

                if(chunk->live_allocations > 0)
                {
                    MLogErrorF(Vulkan,"[MemoryPool] Shutdown with {} live sub-allocations (chunk={:p} vkMemory={:p})",
                              chunk->live_allocations,
                              (void *)chunk,
                              (void *)(uintptr_t)chunk->memory);
                }

                ++stats.chunk_free_count;
                DestroyChunk(chunk);
            }

            bucket->chunks.Clear();
            delete bucket;
        }

        buckets.Clear();
    }
}//namespace hgl::vulkan
