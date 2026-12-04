#pragma once

/**
 * ResourceBorrow —— 句柄的 **RAII 短借用**（R2-1）。
 *
 * 使用场景：调用方需要在一次调用/一次录制内安全使用某个资源，但**不**打算
 * 跨帧持有它。与长期依赖（模板→几何）的区别：
 *
 *   长期依赖：阻止资源被受理卸载，持有者身份可被反向枚举。
 *   短借用：  **不**阻止逻辑失效；只保证在借用期内载荷不被物理交还/销毁。
 *
 * 这正是「逻辑失效」与「物理回收」解耦后 CPU 侧的对应语义：资源可以在你读它
 * 的中途被判定失效（新的 Resolve/Borrow 会失败），但你手上的这份数据仍然有效，
 * 直到你归还 —— 然后才交给所有者销毁。
 *
 * 三条硬约束：
 *   1. 移动语义、禁止拷贝：借用必须恰好归还一次。
 *   2. 析构自动归还；不使用 `Release()` 也能正确归还。
 *   3. 不延长句柄的「可解析性」：`Get()` 返回的是借用那一刻解析到的载荷，
 *      不代表资源仍然 Alive。
 */

#include <hgl/core/GenerationalSlotMap.h>

namespace hgl
{
    template<typename Tag, typename Payload>
    class ResourceBorrow
    {
    public:

        using Handle = ResourceHandle<Tag>;
        using Map    = GenerationalSlotMap<Tag, Payload>;

    private:

        Map *    map     = nullptr;
        Handle   handle;
        Payload *payload = nullptr;

    public:

        ResourceBorrow() = default;

        /// 借用失败（句柄失效/域不匹配）时对象为「空」，不影响任何状态。
        ResourceBorrow(Map &slot_map, const Handle borrowed_handle)
            : map(&slot_map), handle(borrowed_handle)
        {
            payload = map->Borrow(handle);
        }

        ~ResourceBorrow()
        {
            Reset();
        }

        ResourceBorrow(const ResourceBorrow &) = delete;
        ResourceBorrow &operator=(const ResourceBorrow &) = delete;

        ResourceBorrow(ResourceBorrow &&other) noexcept
            : map(other.map), handle(other.handle), payload(other.payload)
        {
            other.map     = nullptr;
            other.payload = nullptr;
            other.handle  = Handle();
        }

        ResourceBorrow &operator=(ResourceBorrow &&other) noexcept
        {
            if (this == &other)
                return *this;

            Reset();

            map     = other.map;
            handle  = other.handle;
            payload = other.payload;

            other.map     = nullptr;
            other.payload = nullptr;
            other.handle  = Handle();

            return *this;
        }

    public:

        bool IsValid() const noexcept { return payload != nullptr; }

        explicit operator bool() const noexcept { return payload != nullptr; }

        Payload *Get() const noexcept { return payload; }

        Payload *operator->() const noexcept { return payload; }

        const Handle &GetHandle() const noexcept { return handle; }

        /// 提前归还（析构会自动做；重复调用安全）。
        void Reset() noexcept
        {
            if (map && payload)
            {
                map->ReturnBorrow(handle);
            }

            map     = nullptr;
            payload = nullptr;
            handle  = Handle();
        }
    };
}//namespace hgl
