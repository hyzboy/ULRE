#ifndef HGL_GRAPH_VULKAN_MEMORY_INCLUDE
#define HGL_GRAPH_VULKAN_MEMORY_INCLUDE

#include<hgl/render/vulkan/VK.h>
#include<hgl/log/Log.h>
#include<hgl/render/vulkan/VkContractAliases.h>
#include<hgl/type/RangeAllocator.h>
namespace hgl::render::vulkan{

class DeviceMemoryPool;
struct DeviceMemoryPoolChunk;

/**
 * Memory usage patterns for Vulkan buffers
 */
enum class MemoryUsage
{
    CPUOnly,        // HOST_VISIBLE | HOST_COHERENT (current default)
    GPUOnly,        // DEVICE_LOCAL (best performance)
    CPUToGPU,       // Staging: HOST_VISIBLE | HOST_COHERENT
    GPUToCPU,       // Readback: HOST_VISIBLE | HOST_CACHED
    ReBAR           // HOST_VISIBLE | HOST_COHERENT | DEVICE_LOCAL (requires Resizable BAR)
};

/**
 * Buffer allocation policy for higher-level buffer creation
 */
enum class BufferAllocPolicy
{
    Auto,           // Prefer ReBAR direct mapping; fallback to staging upload
    CPUVisible,     // HOST_VISIBLE | HOST_COHERENT
    GPUOnly,        // DEVICE_LOCAL (use staging for uploads)
    StagedUpload,   // Explicit staging upload to GPU-local buffer
    Readback,       // HOST_VISIBLE | HOST_CACHED
    GPUDeviceLocal  // DEVICE_LOCAL pure: no host mirror; filled only by GpuUploadQueue DMA (Map/Write forbidden)
};

class DeviceMemory
{
    OBJECT_LOGGER

    VkDevice                device;
    VkDeviceMemory          memory;
    VkMemoryRequirements    req;
    uint32_t                index;
    uint32_t                properties;

    VkMappedMemoryRange     memory_range;
    VkDeviceSize            nonCoherentAtomSize;
    VkDeviceSize            mapped_offset = 0;  ///< 相对本子分配的映射起点
    VkDeviceSize            mapped_size = 0;    ///< 相对本子分配的映射长度

    VkDeviceSize            memory_offset = 0;      ///< 在底层 VkDeviceMemory 内的绑定字节偏移
    VkDeviceSize            allocation_size = 0;    ///< 底层 VkDeviceMemory 的总字节数（独占=req.size，池化=Chunk 大小）
    VkDeviceSize            mapped_base_offset = 0; ///< 实际 vkMapMemory 区间在底层 VkDeviceMemory 内的起点
    VkDeviceSize            mapped_base_size = 0;   ///< 实际 vkMapMemory 区间长度

    bool                    owns_memory = true;     ///< true=独占所有权，析构时 free+untrack
    bool                    persistent_mapped = false; ///< 池化 Chunk 已持久映射（不可重复 vkMapMemory）
    void *                  persistent_ptr = nullptr;  ///< 指向本子分配起始处的持久映射指针
    DeviceMemoryPool *      pool_owner = nullptr;
    DeviceMemoryPoolChunk * pool_chunk = nullptr;
    hgl::RangeAllocation    pool_allocation; ///< 在 chunk 区间分配器中的身份句柄

    bool                    is_mapped;  // Track mapping state to avoid double map/unmap
    void *                  mapped_ptr; // Store mapped pointer for reuse

private:

    friend class Device;
    friend class DeviceMemoryPool;

    DeviceMemory(VkDevice dev,VkDeviceMemory dm,const VkMemoryRequirements &mr,const uint32 i,const uint32_t p,const VkDeviceSize cas);
    DeviceMemory(VkDevice dev,VkDeviceMemory dm,VkDeviceSize offset,VkDeviceSize alloc_size,
                 void *persistent_base,const VkMemoryRequirements &mr,const uint32 i,const uint32_t p,const VkDeviceSize cas,
                 DeviceMemoryPool *pool,DeviceMemoryPoolChunk *chunk,const hgl::RangeAllocation &allocation);

public:

    virtual ~DeviceMemory();

    operator VkDeviceMemory(){return memory;}

    const VkMemoryRequirements &GetRequirements ()const{return req;}

    const uint32_t              GetType         ()const{return req.memoryTypeBits;}
    const VkDeviceSize          GetSize         ()const{return req.size;}
    const VkDeviceSize          GetAlignment    ()const{return req.alignment;}
    const uint32_t              GetTypeIndex    ()const{return index;}
    const uint32_t              GetProperties   ()const{return properties;}

    const VkDeviceSize          GetMemoryOffset ()const{return memory_offset;}
    const VkDeviceSize          GetAllocationSize()const{return allocation_size;}
    const bool                  OwnsMemory      ()const{return owns_memory;}
    const bool                  IsPersistentMapped()const{return persistent_mapped;}
    void *                      GetPersistentBase()const{return persistent_ptr;}

    bool    IsMapped    ()const{return is_mapped;}
    VkDeviceSize GetMappedOffset() const { return mapped_offset; }
    VkDeviceSize GetMappedSize() const { return mapped_size; }

    void *  Map         ();
    void *  Map         (VkDeviceSize offset,VkDeviceSize size);
    void    Unmap       ();

    bool    Write       (const void *ptr,VkDeviceSize start,  VkDeviceSize size);
    bool    Write       (const void *ptr,                     VkDeviceSize size)  {return Write(ptr,0,size);}
    bool    Write       (const void *ptr)                                         {return Write(ptr,0,req.size);}

    bool    BindBuffer  (VkBuffer buffer);
    bool    BindImage   (VkImage image);

    void    Flush       (VkDeviceSize,VkDeviceSize);
    void    Flush       (VkDeviceSize size){Flush(0,size);}
    bool    InvalidateMapped();
};//class DeviceMemory
}//namespace hgl::render::vulkan
#endif//HGL_GRAPH_VULKAN_MEMORY_INCLUDE
