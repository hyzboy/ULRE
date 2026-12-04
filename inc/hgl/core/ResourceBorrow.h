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
 * 寿命（rh1-control-store）：借用持有**控制存储的强引用**，而不是槽表的裸指针。
 * 所有者先析构时，控制块由这份引用保活，归还仍然安全；归还后再由最后一个引用
 * 释放控制存储。旧实现保存 `Map*`，owner 先死即 UAF。
 *
 * 三条硬约束：
 *   1. 移动语义、禁止拷贝：借用必须恰好归还一次。
 *   2. 析构自动归还；不使用 `Reset()` 也能正确归还。
 *   3. 不延长句柄的「可解析性」：`Get()` 返回的是借用那一刻解析到的载荷，
 *      不代表资源仍然 Alive。
 */

#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/type/Smart.h>

namespace hgl
{
    template<typename Tag, typename Payload>
    class ResourceBorrow
    {
    public:

        using Handle = ResourceHandle<Tag>;
        using Store  = ResourceControlStore<Tag, Payload>;
        using Map    = GenerationalSlotMap<Tag, Payload>;

    private:

        SharedPtr<Store> store;
        Handle           handle;
        Payload *        payload = nullptr;
        BorrowStatus     status  = BorrowStatus::StoreUnavailable;

    public:

        ResourceBorrow() = default;

        /// 从槽表借用：复制控制存储的强引用，不保留槽表地址。
        ResourceBorrow(Map &slot_map, const Handle borrowed_handle)
            : store(slot_map.ShareControlStore()), handle(borrowed_handle)
        {
            AssignStatus();
        }

        /// 从共享控制存储借用（所有者已不存在的场景）。
        ResourceBorrow(const SharedPtr<Store> &shared_store, const Handle borrowed_handle)
            : store(shared_store), handle(borrowed_handle)
        {
            AssignStatus();
        }

        /// 生产侧推荐入口：拿到的就是带租约的 RAII 句柄，不留裸指针逃逸口。
        static ResourceBorrow Borrow(Map &slot_map, const Handle borrowed_handle)
        {
            return ResourceBorrow(slot_map, borrowed_handle);
        }

        static ResourceBorrow Borrow(const SharedPtr<Store> &shared_store, const Handle borrowed_handle)
        {
            return ResourceBorrow(shared_store, borrowed_handle);
        }

        /// 带原因的成功/失败结论（rh2-borrow）：调用方不必靠空指针猜原因。
        static ResourceBorrow TryBorrow(Map &slot_map, const Handle borrowed_handle,
                                        BorrowStatus *out_status = nullptr)
        {
            ResourceBorrow borrow(slot_map, borrowed_handle);

            if (out_status)
                *out_status = borrow.status;

            return borrow;
        }

        static ResourceBorrow TryBorrow(const SharedPtr<Store> &shared_store,
                                        const Handle borrowed_handle,
                                        BorrowStatus *out_status = nullptr)
        {
            ResourceBorrow borrow(shared_store, borrowed_handle);

            if (out_status)
                *out_status = borrow.status;

            return borrow;
        }

        ~ResourceBorrow()
        {
            Reset();
        }

        ResourceBorrow(const ResourceBorrow &) = delete;
        ResourceBorrow &operator=(const ResourceBorrow &) = delete;

        ResourceBorrow(ResourceBorrow &&other) noexcept
            : store(other.store), handle(other.handle), payload(other.payload),
              status(other.status)
        {
            other.store   = SharedPtr<Store>();
            other.payload = nullptr;
            other.handle  = Handle();
            other.status  = BorrowStatus::StoreUnavailable;
        }

        ResourceBorrow &operator=(ResourceBorrow &&other) noexcept
        {
            if (this == &other)
                return *this;

            Reset();

            store    = other.store;
            handle   = other.handle;
            payload  = other.payload;
            status   = other.status;

            other.store   = SharedPtr<Store>();
            other.payload = nullptr;
            other.handle  = Handle();
            other.status  = BorrowStatus::StoreUnavailable;

            return *this;
        }

    private:

        /// 取一次租约并记录结论；失败即为空租约，不持有强引用，但保留真实失败原因。
        void AssignStatus() noexcept
        {
            const BorrowStatus result = store ? store->TryBorrow(handle, payload)
                                              : BorrowStatus::StoreUnavailable;

            if (result != BorrowStatus::Ok)
            {
                // 手工清场而不是调用 Reset()：Reset 会把结论改写成 Released，
                // 调用方就拿不到「为什么借不到」了（rh2-borrow）。
                store   = SharedPtr<Store>();
                payload = nullptr;
                handle  = Handle();
                status  = result;
                return;
            }

            status = BorrowStatus::Ok;
        }

    public:

        bool IsValid() const noexcept { return payload != nullptr; }

        /// 最近一次取得的结论（`Ok` 以外都表示空租约；归还后为 `Released`）。
        BorrowStatus GetStatus() const noexcept { return status; }

        explicit operator bool() const noexcept { return payload != nullptr; }

        Payload *Get() const noexcept { return payload; }

        Payload *operator->() const noexcept { return payload; }

        const Handle &GetHandle() const noexcept { return handle; }

        /// 提前归还（析构会自动做；重复调用安全）。不分配、不访问槽表。
        /// 归还后结论变为 `Released`，不得再报告 `Ok`（rh2-borrow）。
        void Reset() noexcept
        {
            if (store && payload)
                store->ReturnBorrow(handle);

            store   = SharedPtr<Store>();
            payload = nullptr;
            handle  = Handle();
            status  = BorrowStatus::Released;
        }
    };
}//namespace hgl
