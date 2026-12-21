#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/render/vulkan/buffer/DeviceMemoryPool.h>
#include<hgl/render/vulkan/PhysicalDevice.h>
#include<hgl/log/Log.h>
#include<cstdint>
#include<cassert>
#include<hgl/render/vulkan/VkContractAliases.h>
namespace hgl::render::vulkan{

const VkDeviceSize Device::GetUBOAlign   (){return attr->physical_device->GetUBOAlign();}
const VkDeviceSize Device::GetSSBOAlign  (){return attr->physical_device->GetSSBOAlign();}
const VkDeviceSize Device::GetUBORange   (){return attr->physical_device->GetUBORange();}
const VkDeviceSize Device::GetSSBORange  (){return attr->physical_device->GetSSBORange();}
DeviceMemory *Device::CreateMemory(const VkMemoryRequirements &req,MemoryPropertyFlags properties, const ObjectNameBuilder &name, const std::source_location &loc)
{
    return CreateMemory(req,properties,0,name,loc);
}

DeviceMemory *Device::CreateMemory(const VkMemoryRequirements &req,MemoryPropertyFlags properties,VkMemoryAllocateFlags alloc_flags, const ObjectNameBuilder &name, const std::source_location &loc)
{
    return CreateMemoryInternal(req,properties,alloc_flags,name,loc,false);
}

DeviceMemory *Device::CreateMemoryInternal(const VkMemoryRequirements &req,MemoryPropertyFlags properties,VkMemoryAllocateFlags alloc_flags, const ObjectNameBuilder &name, const std::source_location &loc, bool is_image)
{
    assert(name.base_name[0] != '\0' && "ERROR: CreateMemory called with empty name! Check the call stack to find where.");
    const int index=attr->physical_device->GetMemoryType(req.memoryTypeBits,properties);

    if(index<0)
        return(nullptr);

    if(memory_pool)
        return memory_pool->Allocate(req,(uint32_t)index,properties,alloc_flags,
                                     is_image?DeviceMemoryPool::Kind::Image:DeviceMemoryPool::Kind::Buffer,
                                     name,loc);

    MemoryAllocateInfo alloc_info(index,req.size);

    VkMemoryAllocateFlagsInfo alloc_flags_info{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO};

    if(alloc_flags)
    {
        alloc_flags_info.flags  = alloc_flags;
        alloc_info.pNext        = &alloc_flags_info;
    }

    VkDeviceMemory memory;

    if(vkAllocateMemory(attr->device,&alloc_info,nullptr,&memory)!=VK_SUCCESS)
        return(nullptr);

    DeviceMemory *result = new DeviceMemory(attr->device,memory,req,index,properties.ToMask(),attr->physical_device->GetLimits().nonCoherentAtomSize);
    TrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)(uintptr_t)memory, name, loc);
    return result;
}

DeviceMemory::DeviceMemory(VkDevice dev,VkDeviceMemory dm,const VkMemoryRequirements &mr,const uint32 i,const uint32_t p,const VkDeviceSize cas)
{
    device=dev;
    memory=dm;
    req=mr;
    index=i;
    properties=p;

    memory_offset       =0;
    allocation_size     =mr.size;
    mapped_base_offset  =0;
    mapped_base_size    =0;
    owns_memory         =true;
    persistent_mapped   =false;
    persistent_ptr      =nullptr;
    pool_owner          =nullptr;
    pool_chunk          =nullptr;
    pool_allocation     =hgl::RangeAllocation();

    is_mapped=false;  // Initially not mapped
    mapped_ptr=nullptr; // No mapped pointer initially

    memory_range.sType  =VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    memory_range.pNext  =nullptr;
    memory_range.memory =memory;

    nonCoherentAtomSize=cas;
}

DeviceMemory::DeviceMemory(VkDevice dev,VkDeviceMemory dm,VkDeviceSize offset,VkDeviceSize alloc_size,
                           void *persistent_base,const VkMemoryRequirements &mr,const uint32 i,const uint32_t p,const VkDeviceSize cas,
                           DeviceMemoryPool *pool,DeviceMemoryPoolChunk *chunk,const hgl::RangeAllocation &allocation)
{
    device=dev;
    memory=dm;
    req=mr;
    index=i;
    properties=p;

    memory_offset       =offset;
    allocation_size     =alloc_size;
    mapped_base_offset  =0;
    mapped_base_size    =alloc_size;
    owns_memory         =false;
    persistent_mapped   =(persistent_base!=nullptr);
    persistent_ptr      =persistent_base;
    pool_owner          =pool;
    pool_chunk          =chunk;
    pool_allocation     =allocation;

    is_mapped=false;
    mapped_ptr=nullptr;

    memory_range.sType  =VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    memory_range.pNext  =nullptr;
    memory_range.memory =memory;

    nonCoherentAtomSize=cas;
}

DeviceMemory::~DeviceMemory()
{
    LogDebugF("[DeviceMemory::~DeviceMemory] this=0x{:x} VkDeviceMemory=0x{:x} offset={} size={}",
              (unsigned long long)(uintptr_t)this, (unsigned long long)(uintptr_t)memory,
              (unsigned long long)memory_offset, req.size);

    if(!owns_memory)
    {
        // 池化子分配：底层 VkDeviceMemory 由 DeviceMemoryPool 持有，
        // 析构时由池归还区间与解除持久映射，不在这里 Untrack/Unmap/Free。
        if(pool_owner && pool_chunk)
            pool_owner->ReleaseAllocation(pool_chunk,pool_allocation);

        return;
    }

    Device *owner = Device::FromDevice(device);
    if (owner)
        owner->UntrackObject(VK_OBJECT_TYPE_DEVICE_MEMORY, (uint64_t)(uintptr_t)memory);

    if(is_mapped)
    {
        vkUnmapMemory(device,memory);
        is_mapped=false;
    }

    vkFreeMemory(device,memory,nullptr);
}

void *DeviceMemory::Map()
{
    if(is_mapped)
    {
        // Already mapped, return existing pointer
        return mapped_ptr;
    }

    if(persistent_mapped)
    {
        is_mapped=true;
        mapped_ptr=persistent_ptr;
        mapped_offset=0;
        mapped_size=req.size;
        mapped_base_offset=memory_offset;
        mapped_base_size=allocation_size - memory_offset;
        return mapped_ptr;
    }

    void *result=nullptr;

    if(vkMapMemory(device,memory,memory_offset,req.size,0,&result)==VK_SUCCESS)
    {
        is_mapped=true;
        mapped_ptr=result;
        mapped_offset = 0;
        mapped_size = req.size;
        mapped_base_offset = memory_offset;
        mapped_base_size = req.size;

        /** 只要是MAP成功，那么数据就可以直接访问

        关键点
        1.  如果你的内存类型是 HOST_VISIBLE 且 HOST_COHERENT
            ?   这类内存通常是“共享内存”（integrated GPU）或“staging buffer”（独立显卡+主机内存）。
            ?   读取和写入都比较高效，类似普通RAM，但带宽和延迟可能略低于纯CPU内存。
            ?   适合CPU直接读写。
        2.  如果你的内存类型是 HOST_VISIBLE 但不是 HOST_COHERENT
            ?   你在写入后需要vkFlushMappedMemoryRanges，读取前需要vkInvalidateMappedMemoryRanges。
            ?   否则CPU和GPU看到的数据可能不同步。
            ?   读取时要注意同步，否则可能读到旧数据。
        3.  如果你的内存类型是纯GPU本地内存（DEVICE_LOCAL，无HOST_VISIBLE）
            ?   你根本无法vkMapMemory，也无法直接读取。

        性能建议
        ?   遍历读取通常比写入慢，因为数据可能在主板内存（staging buffer），而不是CPU缓存友好的区域。
        ?   如果只是偶尔小范围读取，影响不大。
        ?   如果频繁大范围遍历，建议：
        ?   尽量减少读取次数和数据量。
        ?   考虑在上传前先在CPU内存准备好数据，必要时用临时buffer。
        ?   如果数据已经上传到GPU且只在GPU用，避免CPU端读取。
        典型用法
        ?   上传数据：CPU写入staging buffer → flush → GPU拷贝到本地显存。
        ?   读取数据：很少直接从映射内存读取，通常是GPU拷贝到staging buffer，再由CPU读取。
        总结
        ?   偶尔小量读取没问题，大范围频繁读取会有性能损失。
        ?   建议只在必要时读取，并优先考虑数据在CPU端准备好后一次性上传。
        */

        return mapped_ptr;
    }

    return(nullptr);
}

void *DeviceMemory::Map(const VkDeviceSize offset,const VkDeviceSize size)
{
    if(offset<0||offset+size>req.size)
        return(nullptr);

    if(is_mapped)
    {
        // Already mapped, return pointer with offset adjustment
        // Note: mapped_ptr points to the start of the mapped region (offset 0)
        return (char*)mapped_ptr + offset;
    }

    if(persistent_mapped)
    {
        is_mapped=true;
        mapped_ptr=persistent_ptr;
        mapped_offset=0;
        mapped_size=req.size;
        mapped_base_offset=memory_offset;
        mapped_base_size=allocation_size - memory_offset;
        return (char*)mapped_ptr + offset;
    }

    // Always map the entire memory to avoid partial mapping conflicts
    void *result=nullptr;

    if(vkMapMemory(device,memory,memory_offset,req.size,0,&result)==VK_SUCCESS)
    {
        is_mapped=true;
        mapped_ptr=result;
        mapped_offset = 0;
        mapped_size = req.size;
        mapped_base_offset = memory_offset;
        mapped_base_size = req.size;
        // Return pointer with requested offset
        return (char*)result + offset;
    }

    return(nullptr);
}

void DeviceMemory::Unmap()
{
    if(!is_mapped)
    {
        // Not currently mapped, skip unmap to avoid validation error
        return;
    }

    if(!persistent_mapped)
        vkUnmapMemory(device,memory);

    is_mapped=false;
    mapped_ptr=nullptr;
    mapped_offset = 0;
    mapped_size = 0;
    mapped_base_offset = 0;
    mapped_base_size = 0;
}

bool DeviceMemory::InvalidateMapped()
{
    if(!is_mapped)
    {
        LogErrorF("[DeviceMemory::InvalidateMapped] Memory is not mapped");
        return false;
    }

    const VkDeviceSize atom = nonCoherentAtomSize>1 ? nonCoherentAtomSize : 1;
    const VkDeviceSize mapped_abs_begin = mapped_base_offset + mapped_offset;
    const VkDeviceSize mapped_abs_end   = mapped_abs_begin + mapped_size;
    const VkDeviceSize mapped_abs_limit = mapped_base_offset + mapped_base_size;
    const VkDeviceSize alloc_limit      = allocation_size ? allocation_size : (memory_offset + req.size);

    VkDeviceSize aligned_begin = (mapped_abs_begin / atom) * atom;
    if(aligned_begin < mapped_base_offset)
        aligned_begin = mapped_base_offset;

    VkDeviceSize aligned_end = ((mapped_abs_end + atom - 1) / atom) * atom;
    if(aligned_end > mapped_abs_limit)
        aligned_end = mapped_abs_limit;
    if(aligned_end > alloc_limit)
        aligned_end = alloc_limit;
    if(aligned_end < aligned_begin)
        aligned_end = aligned_begin;

    if(aligned_end == aligned_begin)
        return true;

    VkMappedMemoryRange range{};
    range.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
    range.memory=memory;
    range.offset=aligned_begin;
    range.size=aligned_end - aligned_begin;
    const VkResult result=vkInvalidateMappedMemoryRanges(device,1,&range);
    if(result!=VK_SUCCESS)
    {
        LogErrorF("[DeviceMemory::InvalidateMapped] vkInvalidateMappedMemoryRanges failed result={}",
                 static_cast<int>(result));
        return false;
    }
    return true;
}

void DeviceMemory::Flush(VkDeviceSize offset,VkDeviceSize size)
{
    if(!is_mapped)
    {
        // Not currently mapped, skip flush to avoid validation error
        return;
    }

    VkDeviceSize aligned_size = size;
    if(size == VK_WHOLE_SIZE)
        aligned_size = VK_WHOLE_SIZE;
    else if(size > 0)
        aligned_size = hgl_align(size, nonCoherentAtomSize);

    if(size == VK_WHOLE_SIZE)
    {
        if(offset < mapped_offset || offset >= mapped_offset + mapped_size)
        {
            LogWarningF("[DeviceMemory::Flush] whole-size offset out of mapped range memory={:p} vkMemory={:p} offset={} mappedOffset={} mappedSize={}",
                        (void *)this,
                        (void *)memory,
                        static_cast<unsigned long long>(offset),
                        static_cast<unsigned long long>(mapped_offset),
                        static_cast<unsigned long long>(mapped_size));
            return;
        }
    }
    else
    {
        const VkDeviceSize mapped_end = mapped_offset + mapped_size;
        if(offset < mapped_offset || offset + aligned_size > mapped_end)
        {
            LogWarningF("[DeviceMemory::Flush] range exceeds mapped region memory={:p} vkMemory={:p} offset={} size={} aligned={} mappedOffset={} mappedSize={}",
                        (void *)this,
                        (void *)memory,
                        static_cast<unsigned long long>(offset),
                        static_cast<unsigned long long>(size),
                        static_cast<unsigned long long>(aligned_size),
                        static_cast<unsigned long long>(mapped_offset),
                        static_cast<unsigned long long>(mapped_size));
            return;
        }
    }

    if(size != VK_WHOLE_SIZE && aligned_size > 0 && offset + aligned_size > req.size)
    {
        LogWarningF("[DeviceMemory::Flush] range overflow memory={:p} vkMemory={:p} offset={} size={} aligned={} memSize={} atomSize={}",
                    (void *)this,
                    (void *)memory,
                    static_cast<unsigned long long>(offset),
                    static_cast<unsigned long long>(size),
                    static_cast<unsigned long long>(aligned_size),
                    static_cast<unsigned long long>(req.size),
                    static_cast<unsigned long long>(nonCoherentAtomSize));
    }

    if(size == VK_WHOLE_SIZE)
    {
        const VkDeviceSize atom = nonCoherentAtomSize>1 ? nonCoherentAtomSize : 1;
        const VkDeviceSize mapped_abs_begin = mapped_base_offset + mapped_offset;
        const VkDeviceSize mapped_abs_end   = mapped_abs_begin + mapped_size;
        const VkDeviceSize mapped_abs_limit = mapped_base_offset + mapped_base_size;
        const VkDeviceSize alloc_limit      = allocation_size ? allocation_size : (memory_offset + req.size);

        VkDeviceSize aligned_begin = (mapped_abs_begin / atom) * atom;
        if(aligned_begin < mapped_base_offset)
            aligned_begin = mapped_base_offset;

        VkDeviceSize aligned_end = ((mapped_abs_end + atom - 1) / atom) * atom;
        if(aligned_end > mapped_abs_limit)
            aligned_end = mapped_abs_limit;
        if(aligned_end > alloc_limit)
            aligned_end = alloc_limit;
        if(aligned_end < aligned_begin)
            aligned_end = aligned_begin;

        memory_range.offset = aligned_begin;
        memory_range.size   = aligned_end - aligned_begin;
    }
    else
    {
        const VkDeviceSize atom = nonCoherentAtomSize>1 ? nonCoherentAtomSize : 1;
        const VkDeviceSize abs_begin = memory_offset + offset;
        const VkDeviceSize abs_end   = abs_begin + aligned_size;
        const VkDeviceSize mapped_abs_limit = mapped_base_offset + mapped_base_size;
        const VkDeviceSize alloc_limit      = allocation_size ? allocation_size : (memory_offset + req.size);

        VkDeviceSize aligned_begin = (abs_begin / atom) * atom;
        if(aligned_begin < mapped_base_offset)
            aligned_begin = mapped_base_offset;

        VkDeviceSize aligned_end = ((abs_end + atom - 1) / atom) * atom;
        if(aligned_end > mapped_abs_limit)
            aligned_end = mapped_abs_limit;
        if(aligned_end > alloc_limit)
            aligned_end = alloc_limit;
        if(aligned_end < aligned_begin)
            aligned_end = aligned_begin;

        memory_range.offset = aligned_begin;
        memory_range.size   = aligned_end - aligned_begin;
    }

    if(memory_range.size == 0)
        return;

    vkFlushMappedMemoryRanges(device,1,&memory_range);
}

bool DeviceMemory::Write(const void *ptr,VkDeviceSize start,VkDeviceSize size)
{
    if(!ptr)return(false);

    if(start > req.size || size > req.size - start)
        return(false);

    // Check if already mapped - use existing mapping
    if(is_mapped)
    {
        if(!mapped_ptr)return false;
        // Use existing mapped pointer (assuming offset matches)
        memcpy((char*)mapped_ptr+start,ptr,size);
        return true;
    }

    if(persistent_mapped)
    {
        if(!persistent_ptr)return false;
        memcpy((char*)persistent_ptr+start,ptr,size);
        return true;
    }

    void *dst=nullptr;

    if(vkMapMemory(device,memory,memory_offset+start,size,0,&dst)!=VK_SUCCESS)
        return(false);

    memcpy(dst,ptr,size);
    vkUnmapMemory(device,memory);
    return(true);
}

bool DeviceMemory::BindBuffer(VkBuffer buffer)
{
    if(!buffer)return(false);

    return(vkBindBufferMemory(device,buffer,memory,memory_offset)==VK_SUCCESS);
}

bool DeviceMemory::BindImage(VkImage image)
{
    if(!image)return(false);

    return(vkBindImageMemory(device,image,memory,memory_offset)==VK_SUCCESS);
}
}//namespace hgl::render::vulkan
