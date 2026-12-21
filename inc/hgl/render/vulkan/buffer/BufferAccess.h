#pragma once

#include<hgl/render/vulkan/buffer/BufferOwner.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

namespace vk_detail{

/**
 * 令牌与记录身份的一次核对（`BufferAddress` / `MappedWindow` 共用同一判据）。
 *
 * 只做「锁一次令牌」这件事，然后要求令牌自带的登记身份与值里记录的完全一致：
 * 错绑（拿别人的令牌）、半登记（捕获后才 BindHandle）、同址重建（换新令牌）都会在这里露出来。
 *
 * 未登记的数据源两边都是 0，此时判据退化为令牌本身 —— 同址重建的新载荷一定带着
 * 新令牌，旧令牌锁不住，所以这条退化并不削弱「重建即失效」。
 *
 * 全过程不解引用载荷（`BufferOwner *` 可能已经是悬垂的，谁都不能拿它做判据）。
 */
inline bool LivenessMatches(const hgl::WeakPtr<BufferLiveness> &token,
                            const BufferHandle &handle,
                            uint64_t owner_id,
                            uint32_t version)
{
    hgl::SharedPtr<BufferLiveness> alive = token.lock();
    if(!alive)
        return false;

    if(version != 0)
    {
        // 捕获时已登记 ⇒ 三项身份必须齐平，句柄代际也不能与令牌错代。
        if(!handle.IsValid() || handle.Generation() != version)
            return false;

        return alive->owner_id == owner_id && alive->generation == version;
    }

    // 捕获时未登记 ⇒ 令牌至今仍未被盖过章，才说明身份没有中途变化。
    return alive->owner_id == 0 && alive->generation == 0;
}

}//namespace vk_detail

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

    /// 捕获时数据源必须是活的（本构造函数要读它的身份）。此后靠令牌自校验。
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

    /// 来源仍存活、且身份与捕获瞬间完全一致时才认为有效；销毁或同址重建都会让旧值失效。
    bool IsValid() const
    {
        return address_ != 0 && vk_detail::LivenessMatches(liveness_, handle_, owner_id_, version_);
    }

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

    bool IsValid() const
    {
        return ptr_ != nullptr && vk_detail::LivenessMatches(liveness_, handle_, owner_id_, version_);
    }

    /// 可写指针；失效给 nullptr。
    void *Resolve() const { return IsValid() ? ptr_ : nullptr; }

    /// 可写窗口字节数；失效给 0。
    VkDeviceSize Size() const { return IsValid() ? size_ : 0; }

    BufferHandle GetHandle()  const { return handle_; }
    uint64_t     GetOwnerID() const { return owner_id_; }
    uint32_t     GetVersion() const { return version_; }
};//class MappedWindow

}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
