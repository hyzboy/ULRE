#pragma once

/**
 * GenerationalSlotMap —— 代际槽位表：`ResourceHandle` 的**唯一**安全解析后端。
 *
 * 职责刻意做窄（不掺业务、不碰 GPU、不做延迟释放）：
 *   BindDomain 绑定本表所属的注册域（分配前、一次性）
 *   Acquire    分配槽位并给出句柄（代际 +1）
 *   TryBorrow  安全解引用入口（RAII 租约）：任何一项不匹配就拒绝并计数；
 *              租约期间载荷不得被物理回收，恰好归还一次
 *   PeekForDiagnostics / ResourceControlStore::PeekUnleased
 *              无租约裸指针的**唯一**入口：每次调用计入 GetUnleasedPeekCount()，
 *              供逐表归因；不得跨帧/跨回收点持有
 *   IsAlive    只判存活，不交裸指针
 *   Release    让句柄立即失效并把槽位交回空闲表（载荷由调用方处置）
 *
 * 存储位置（rh1-control-store）：控制块与索引已搬进独立的
 * `ResourceControlStore`，由 `SharedPtr` 管理。本类只是**门面**：
 *
 *   · 槽表持有一份强引用；
 *   · 借用租约（`ResourceBorrow`）持有另一份；
 *   · 所有者析构后控制块仍活着，直到最后一个借用归还 —— 归还不再触碰
 *     已销毁的槽表对象。
 *
 * 为什么必须绑定域：`(kind, index, generation)` 在两个同类型注册表之间可以完全
 * 相同。没有域身份时，跨表持有的旧句柄会静默命中别人的对象（R0 审计结论）。
 * 未绑定域的表**拒绝分配**（fail-closed），不给出任何可以被别人猜中的身份。
 *
 * 为什么 Release 不 delete 载荷：资源可能仍被已提交但未完成的 GPU 命令引用。
 * 立即析构就是 UAF。本类型只负责「CPU 侧身份失效」，物理回收由延迟退役队列按
 * 完成证据决定。
 *
 * 线程契约：**拥有者线程**。渲染侧所有句柄分配/释放都在主线程录制阶段；跨线程
 * 读由遥测快照在帧边界取副本完成。存储层不加锁。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/type/ManagedArray.h>`、
 * `<hgl/type/Smart.h>`；本头文件不主动打印日志。
 */

#include <hgl/core/ResourceControlStore.h>
#include <hgl/core/ResourceAuthority.h>
#include <hgl/core/ResourceReleaseContext.h>
#include <hgl/type/Smart.h>

namespace hgl
{
    template<typename Tag, typename Payload>
    class GenerationalSlotMap
    {
    public:

        using Handle = ResourceHandle<Tag>;
        using Store  = ResourceControlStore<Tag, Payload>;
        using Stats  = typename Store::Stats;
        using ReleaseResult = SlotReleaseResult;

        /// 显式关闭的结论：借用未归还时必须可判定地阻塞，而不是强行销毁。
        enum class CloseResult : uint8
        {
            Closed = 0,
            BlockedByUses,   ///< 仍有借用：域已进入 Closing（禁止新生产），可归还后重试
            AlreadyClosed,
            Failed,
        };
        using Authority = SlotMapAuthority<Tag, Payload>;

    private:

        /// 独立控制存储：本表与全部借用租约共享所有权。
        SharedPtr<Store> store { new Store() };

        /// 独立活目录中的解析后端（owner 析构即注销）。
        SharedPtr<ResourceAuthority> authority;
        bool authority_registered = false;

        /**
         * 可选的释放上下文：关闭时必须把「仍在途的回收任务」也算作占用。
         *
         * 只保留状态块的**弱引用**与稳定 ID：上下文对象先死时这里不会变成
         * 悬空裸指针，读取在途数时提升为强引用，读完即释放。
         */
        WeakPtr<ReleaseContextStore> release_store;
        uint64                       release_context_id = 0;

    public:

        /**
         * 绑定释放上下文（rh2-domain-close-leases / rh2-release-context）。
         *
         * 绑定后 `TryClose` 会同时检查借用与在途释放任务：只要还有任何一种占用，
         * 关闭返回 `BlockedByUses`，不会强行销毁。传 nullptr 解除绑定。
         */
        void BindReleaseContext(ResourceReleaseContext *context) noexcept
        {
            if (!context)
            {
                release_store = WeakPtr<ReleaseContextStore>();
                release_context_id = 0;
                return;
            }

            release_store = WeakPtr<ReleaseContextStore>(context->GetStore());
            release_context_id = context->GetId();
        }

        /// 已绑定的释放上下文 ID（0 = 未绑定）。身份不是裸地址，同址重建不会串号。
        uint64 BoundReleaseContextId() const noexcept { return release_context_id; }

        uint32 PendingReleaseTaskCount() const noexcept
        {
            SharedPtr<ReleaseContextStore> store = release_store.lock();

            // 上下文已消亡/已关闭 ⇒ 不存在可等待的在途任务（未完成部分已按 Lost 记）。
            if (!store || !store->IsAlive())
                return 0;

            return store->GetStats().pending;
        }

    public:

        GenerationalSlotMap() = default;

        ~GenerationalSlotMap()
        {
            UnregisterAuthority();

            // 所有者析构 = 违约关闭的兜底：域必须关闭，否则旧句柄会一直指向
            // 一个再也不会有人解析的域。显式关闭过的owner重复调用返回 false。
            if (store->GetDomain() != 0)
                CloseDomain();
        }

        /// 表持有域绑定与控制块，复制会产生两套「同一身份」的解析后端。
        GenerationalSlotMap(const GenerationalSlotMap &) = delete;
        GenerationalSlotMap &operator=(const GenerationalSlotMap &) = delete;

    private:

        bool RegisterAuthority() noexcept
        {
            if (authority_registered)
                return true;

            const uint64 domain = store->GetDomain();
            if (domain == 0)
                return false;

            if (!authority)
                authority = SharedPtr<ResourceAuthority>(
                    static_cast<ResourceAuthority *>(new Authority(store)));

            if (!GetResourceAuthorityDirectory().Register(authority))
                return false;

            authority_registered = true;
            return true;
        }

        void UnregisterAuthority() noexcept
        {
            if (!authority_registered)
                return;

            GetResourceAuthorityDirectory().Unregister(store->GetDomain());
            authority_registered = false;
        }

    public:

        /// 控制存储裸指针（借用租约构造用；持有 `ShareControlStore()` 才保证寿命）。
        Store *GetControlStore() const noexcept { return store; }

        /// 共享控制存储强引用（`ResourceBorrow` 用它跨越 owner 生命周期）。
        SharedPtr<Store> ShareControlStore() const noexcept { return store; }

        bool BindDomain(const uint64 domain_id) noexcept
        {
            // 幂等重复绑定：同一个域再次调用只补登记。
            if (store->GetDomain() == domain_id && domain_id != 0)
                return RegisterAuthority();

            if (!store->BindDomain(domain_id))
                return false;

            return RegisterAuthority();
        }

        uint64 GetDomain() const noexcept { return store->GetDomain(); }

        bool SetDomainAuthority(const ResourceDomainRegistry *authority) noexcept
        {
            return store->SetDomainAuthority(authority);
        }

        const ResourceDomainRegistry *GetDomainAuthority() const noexcept
        {
            return store->GetDomainAuthority();
        }

        bool SetSlotCapacityForTesting(const uint32 limit) noexcept
        {
            return store->SetSlotCapacityForTesting(limit);
        }

        uint32 SlotCapacityLimit() const noexcept { return store->SlotCapacityLimit(); }

        /**
         * 关闭本表的域（所有者显式关闭时调用）。
         *
         * 语义：先让全部槽位失效，再把域置为 Closing→Closed。此后任何解析都必然
         * 失败。**注意**：本函数不检查借用——借用期的关闭准入由上层关闭协议负责
         * （rh1-domain-close 只验收基础关闭，租约关闭见 rh2-domain-close-leases）。
         *
         * @return false = 未绑定域 / 权威缺失 / 该域已经 Closed（重复关闭）
         */
        bool CloseDomain() noexcept
        {
            const uint64 domain = store->GetDomain();
            ResourceDomainRegistry *domain_registry =
                const_cast<ResourceDomainRegistry *>(store->GetDomainAuthority());

            if (domain == 0 || !domain_registry)
                return false;

            store->InvalidateAll();

            if (!domain_registry->BeginClose(domain))
                return false;

            const bool closed = domain_registry->MarkClosed(domain);

            // 域已关闭：目录条目不再需要；旧句柄经目录查找直接失败。
            UnregisterAuthority();

            return closed;
        }

        /// 是否仍有借用未归还（上层关闭协议据此返回 Blocked）。
        bool HasOutstandingBorrows() const noexcept { return store->HasOutstandingBorrows(); }

        /**
         * 显式关闭（rh2-domain-close-leases）。
         *
         * 顺序：先 `BeginClose`（禁止新登记/新解析）→ 逻辑失效全部槽位 →
         * 若仍有借用则返回 `BlockedByUses` 并保留控制状态，等待租约归还后重试；
         * 无借用才 `MarkClosed`。
         *
         * 与 `CloseDomain()` 的区别：后者不做借用准入，仅作为违约析构兜底。
         */
        CloseResult TryClose() noexcept
        {
            const uint64 domain = store->GetDomain();
            ResourceDomainRegistry *domain_registry =
                const_cast<ResourceDomainRegistry *>(store->GetDomainAuthority());

            if (domain == 0 || !domain_registry)
                return CloseResult::Failed;

            // 已在 Closed：重复关闭可判定。
            if (!domain_registry->BeginClose(domain))
                return CloseResult::AlreadyClosed;

            // 关闭尝试立即禁止新生产；已有句柄同时失效。
            store->InvalidateAll();

            if (store->HasOutstandingBorrows() || PendingReleaseTaskCount() != 0)
                return CloseResult::BlockedByUses;

            if (!domain_registry->MarkClosed(domain))
                return CloseResult::AlreadyClosed;

            UnregisterAuthority();
            return CloseResult::Closed;
        }

        /// 把设备代际同时写入本表与域记录（完整 64 位，不截断）。
        ///
        /// 只允许在任何资源登记之前绑定一次；设备重建必须建立新域，
        /// 不允许对已发过身份的存活域原地改代际。
        bool BindDeviceGeneration(const uint64 generation) noexcept
        {
            const uint64 domain = store->GetDomain();
            ResourceDomainRegistry *domain_registry =
                const_cast<ResourceDomainRegistry *>(store->GetDomainAuthority());

            if (domain == 0 || !domain_registry)
                return false;

            const uint64 previous = store->ExpectedDeviceGeneration();

            // 先改本表期望（失败时域记录未动，无部分更新）。
            if (!store->BindExpectedDeviceGeneration(generation))
                return false;

            if (!domain_registry->SetDeviceGeneration(domain, generation))
            {
                store->BindExpectedDeviceGeneration(previous);   // 回滚，保持无部分更新
                return false;
            }

            return true;
        }

        uint64 GetDeviceGeneration() const noexcept
        {
            return store->ExpectedDeviceGeneration();
        }

        /// 设备代际推进（设备重建模拟）：让全部旧句柄失效，且**不再接受**新分配。
        ///
        /// 真实设备重建必须建立新域；本接口只用于证明「旧表不会被复用」。
        void AdvanceDeviceGeneration() noexcept
        {
            store->AdvanceExpectedDeviceGeneration();
            store->InvalidateAll();
        }

        Handle Acquire(Payload *payload) { return store->Acquire(payload); }

        /**
         * 诊断/断言用的非租约观察（rh2-borrow）。
         *
         * 这里**不再**提供名为 `Resolve` 的公开裸指针入口：调用方必须显式选择
         * 「我要一份有租约的借用」(`ResourceBorrow`) 还是「我只是在诊断里看一眼」。
         * 本函数的返回值**不得**跨帧/跨调用持有 —— 它不阻止物理回收；每次调用都
         * 计入 `GetUnleasedPeekCount()`，便于逐表归因未走租约的生产解析。
         */
        Payload *PeekForDiagnostics(const Handle handle) { return store->PeekUnleased(handle); }
        const Payload *PeekForDiagnostics(const Handle handle) const { return store->PeekUnleased(handle); }

        /// 本表无租约裸指针窥探的累计次数（生产逃逸归因用，rh2-borrow）。
        uint64 GetUnleasedPeekCount() const noexcept { return store->GetStats().unleased_peek_count; }

        bool IsAlive(const Handle handle) const noexcept { return store->IsAlive(handle); }

        /// 带原因的借用结论；成功时返回的载荷必须由 `ReturnBorrow` 归还。
        BorrowStatus TryBorrow(const Handle handle, Payload *&out_payload) noexcept
        {
            return store->TryBorrow(handle, out_payload);
        }

        /// 登记事务的槽表侧准备：只预留容量，不改变身份。
        bool ReserveSlotCapacityForRegistration() noexcept
        {
            return store->ReserveSlotCapacityForRegistration();
        }

        bool ReturnBorrow(const Handle handle) noexcept { return store->ReturnBorrow(handle); }

        void TakePendingReleased(ValueArray<Payload *> &out) { store->TakePendingReleased(out); }

        using PendingRelease = typename Store::PendingRelease;

        void TakePendingReleaseRecords(ValueArray<PendingRelease> &out)
        {
            store->TakePendingReleaseRecords(out);
        }

        const ValueArray<PendingRelease> &PeekPendingReleases() const noexcept
        {
            return store->PeekPendingReleases();
        }

        uint32 BorrowedSlotCount() const noexcept { return store->BorrowedSlotCount(); }

        /// 三态释放：可区分「已交出」「因借用推迟」「失败且未变」。
        ReleaseResult ReleaseSlot(const Handle handle, Payload *&out_payload) noexcept
        {
            return store->ReleaseSlot(handle, out_payload);
        }

        /// 兼容包装：只在真正交出载荷时返回它。
        Payload *Release(const Handle handle) noexcept { return store->Release(handle); }

        Stats GetStats() const noexcept { return store->GetStats(); }

        Handle FindHandle(const Payload *payload) const noexcept
        {
            return store->FindHandle(payload);
        }

        template<typename Predicate>
        Handle FindIf(Predicate &&pred) const noexcept
        {
            return store->FindIf(pred);
        }

        void InvalidateAll() noexcept { store->InvalidateAll(); }

        uint32 Capacity() const noexcept { return store->Capacity(); }

        void TakeAllAlive(ValueArray<Payload *> &out) const { store->TakeAllAlive(out); }

        bool SetFreeSlotGenerationForTesting(const uint32 index,
                                             const uint32 generation) noexcept
        {
            return store->SetFreeSlotGenerationForTesting(index, generation);
        }

        /// 测试专用故障注入（委托控制存储）。
        void SetFaultInjectionForTesting(const bool acquire_failure,
                                         const bool free_reserve_failure,
                                         const bool pending_reserve_failure) noexcept
        {
            store->SetFaultInjectionForTesting(acquire_failure,
                                               free_reserve_failure,
                                               pending_reserve_failure);
        }
    };
}//namespace hgl
