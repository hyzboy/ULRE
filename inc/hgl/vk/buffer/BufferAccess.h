#pragma once

#include<hgl/vk/buffer/BufferOwner.h>

namespace hgl::graph{

/**
 * BufferAddress —— 自校验的设备地址值类型。
 *
 * 为什么不是裸 `uint64_t`：BDA 是「一次性铸出来、长期留用」的典型形态
 * （SSBO 行池、几何绘制参数、bindless 描述符表都缓存它）。只存地址的做法无法区分
 * 「同一块缓冲」与「同址重建的另一块缓冲」，于是旧地址会静默命中新数据。
 *
 * 本类型把地址与其来源身份绑在一起：句柄、载荷唯一序号、槽位代际、存活令牌。
 * `Resolve()` 每次重新确认「当初那份分配还活着」，否则返回 0 —— 消费者拿不到
 * 一个已死对象的地址，且全过程不解引用载荷。
 */
class BufferAddress
{
    VkDeviceSize address_  = 0;
    BufferHandle handle_;
    uint64_t     owner_id_ = 0;
    uint32_t     version_  = 0;

    hgl::WeakPtr<BufferLiveness> liveness_;

public:

    BufferAddress() = default;

    BufferAddress(const VkDeviceSize address, const BufferOwner *owner)
    {
        if(!owner)
            return;

        address_  = address;
        handle_   = owner->GetHandle();
        owner_id_ = owner->GetUniqueID();
        version_  = owner->GetBufferVersion();
        liveness_ = owner->GetLiveness();
    }

    /// 来源仍存活时才认为有效；载荷销毁或同址重建都会让旧值失效。
    bool IsValid() const { return address_ != 0 && bool(liveness_.lock()); }

    /// 有效地址；失效一律给 0，调用方无法把死地址交给 GPU。
    VkDeviceSize Resolve() const { return IsValid() ? address_ : 0; }

    BufferHandle GetHandle()  const { return handle_; }
    uint64_t     GetOwnerID() const { return owner_id_; }
    uint32_t     GetVersion() const { return version_; }
};//class BufferAddress

/**
 * MappedWindow —— 自校验的映射窗口值类型。
 *
 * 与 BufferAddress 同源同判据，只是载荷换成「CPU 可写指针 + 字节数」。
 * 长期缓存映射指针（行池、暂存镜像）必须存它而不是裸指针：缓冲销毁或重建后
 * `Resolve()` 立刻给 nullptr，写入路径不会落到已释放的内存上。
 */
class MappedWindow
{
    void        *ptr_      = nullptr;
    VkDeviceSize size_     = 0;
    BufferHandle handle_;
    uint64_t     owner_id_ = 0;
    uint32_t     version_  = 0;

    hgl::WeakPtr<BufferLiveness> liveness_;

public:

    MappedWindow() = default;

    MappedWindow(void *ptr, const VkDeviceSize size, const BufferOwner *owner)
    {
        if(!owner || !ptr)
            return;

        ptr_      = ptr;
        size_     = size;
        handle_   = owner->GetHandle();
        owner_id_ = owner->GetUniqueID();
        version_  = owner->GetBufferVersion();
        liveness_ = owner->GetLiveness();
    }

    bool IsValid() const { return ptr_ != nullptr && bool(liveness_.lock()); }

    /// 可写指针；失效给 nullptr。
    void *Resolve() const { return IsValid() ? ptr_ : nullptr; }

    /// 可写窗口字节数；失效给 0。
    VkDeviceSize Size() const { return IsValid() ? size_ : 0; }

    BufferHandle GetHandle()  const { return handle_; }
    uint64_t     GetOwnerID() const { return owner_id_; }
    uint32_t     GetVersion() const { return version_; }
};//class MappedWindow

}//namespace hgl::graph
