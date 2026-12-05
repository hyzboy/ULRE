#pragma once

#include<hgl/vk/buffer/BufferMemory.h>
#include<hgl/vk/buffer/BufferPolicy.h>
#include<hgl/vk/buffer/IGPUBuffer.h>
#include<hgl/vk/VK.h>
#include<hgl/vk/VKFrameSubmission.h>
#include<hgl/sync/Atomic.h>

namespace hgl::graph{

/**
 * Buffer 载荷的进程唯一身份序号（从 1 起，0 保留给「无资源」）。
 *
 * 与 `Texture::unique_id_` 同一口径：用途集合（`ResourceUseSet`）按
 * `(owner_id, generation)` 认资源，而 `BufferOwner` 及其派生类既没有句柄表
 * 槽号（暂存缓冲根本不进表），也没有重建代际字段 —— 缓冲被销毁后重建得到的是
 * **新对象、新序号**，因此 generation 恒为 0 是诚实的，不是省略。
 */
inline uint64_t NextBufferOwnerID()
{
    static hgl::atom_uint64 next_uid{1};
    return next_uid.fetch_add(1,std::memory_order_relaxed);
}

/**
 * Aggregate holding the three Vulkan handles owned by any GPU buffer.
 * Formerly defined inside VKBuffer.h; moved here so BufferOwner can use it
 * without creating a circular dependency.
 */
struct DeviceBufferData
{
    VkBuffer                buffer  = nullptr;
    DeviceMemory           *memory  = nullptr;
    VkDescriptorBufferInfo  info;
    VkBufferUsageFlags      usage   = 0;
    VkDeviceSize            size    = 0;
};//struct DeviceBufferData

/**
 * BufferKind — 载荷的 Buffer 子类判别位。
 *
 * 为什么需要：Buffer 句柄表（`GenerationalSlotMap<BufferTag, BufferOwner>`）的载荷
 * 取**基类**，这样 VAB / IBO / DeviceBuffer / 间接缓冲可以共用同一张表与同一个域。
 * 但 `ResourceHandle` 的位布局里没有子类字段，句柄本身无法区分「这是 IBO 还是 VAB」。
 * 于是把判别位放在载荷上：按 IBO 解析时必须核对 `GetBufferKind()==Index`，
 * 否则 `static_cast<IndexBuffer *>` 就是把 VAB 当 IBO 用的类型混淆。
 *
 * `Unknown` 是**未迁移**的诚实标记：尚未接入句柄表的子类保持它，接入时才置位。
 */
enum class BufferKind : uint8
{
    Unknown      = 0,
    Device       = 1,   ///< DeviceBuffer（UBO/SSBO/INBO）
    VertexAttrib = 2,   ///< VertexAttribBuffer
    Index        = 3,   ///< IndexBuffer
    Indirect     = 4,   ///< IndirectCommandBuffer
};//enum class BufferKind

/**
 * BufferOwner — thin base class for all GPU buffer types.
 *
 * Owns: VkBuffer + DeviceMemory + IGPUBuffer (upload path).
 * Shared by DeviceBuffer (UBO/SSBO), VertexAttribBuffer, IndexBuffer, IndirectCommandBuffer<T>.
 *
 * Destructor: if staged_source is set, delegates cleanup to it (it owns the allocations).
 *             Otherwise destroys buf.buffer via vkDestroyBuffer and deletes buf.memory.
 */
class BufferOwner
{
protected:

    VkDevice         device        = VK_NULL_HANDLE;
    DeviceBufferData buf;

    // Owns the IGPUBuffer implementation for write routing + lifecycle.
    // Set by factory via SetStagedSource(). nullptr only for pure device-local buffers.
    IGPUBuffer      *staged_source = nullptr;

    // ECS routing hint — set by factory via SetUpdateClass.
    BufferUpdateClass update_class = BufferUpdateClass::Default;

    // 子类判别位：由子类构造函数置位，句柄表按它拒绝错类型解析。
    BufferKind buffer_kind = BufferKind::Unknown;

    // 资源身份：用途集合/依赖闭包按它认资源（见 NextBufferOwnerID 注释）。
    uint64_t owner_id_ = NextBufferOwnerID();

    BufferOwner() = default;

    BufferOwner(VkDevice d, const DeviceBufferData &b) : device(d), buf(b) {}

public:

    virtual ~BufferOwner();

            VkBuffer                    GetBuffer    () const { return buf.buffer; }
            VkDevice                    GetVkDevice  () const { return device; }
            DeviceMemory               *GetMemory    () const { return buf.memory; }
            VkDeviceMemory              GetVkMemory  () const { return buf.memory->operator VkDeviceMemory(); }
    const   VkDescriptorBufferInfo     *GetBufferInfo() const { return &buf.info; }
            VkDeviceSize                GetSize      () const { return buf.info.range; }

    void        SetStagedSource(IGPUBuffer *s)  { staged_source = s; }
    IGPUBuffer *GetStagedSource()         const { return staged_source; }

    IGPUBuffer       *GetGPUBuffer()       { return staged_source; }
    const IGPUBuffer *GetGPUBuffer() const { return staged_source; }

    void              SetUpdateClass(BufferUpdateClass c) { update_class = c; }
    BufferUpdateClass GetUpdateClass()               const { return update_class; }

    BufferKind        GetBufferKind()                const { return buffer_kind; }

    /// 进程唯一身份（0 不会出现）；用途集合/依赖闭包的资源键来源。
    uint64_t          GetUniqueID()                  const noexcept { return owner_id_; }

    /// 用途集合资源键。generation 恒 0：重建缓冲即新对象新序号，不存在同代际复用。
    ResourceKey       GetResourceKey()               const
    {
        ResourceKey key;
        key.owner_id   = owner_id_;
        key.generation = 0u;
        return key;
    }

};//class BufferOwner

}//namespace hgl::graph
