#pragma once

/**
 * ResourceControlStore —— 资源槽位控制块与索引的**独立**存储（rh1-control-store）。
 *
 * 为什么不能继续把它当作 `GenerationalSlotMap` 的成员：
 *
 *   借用（`ResourceBorrow`）在归还时要访问控制块。若控制块由槽表成员持有，一旦
 *   所有者在借用归还前析构，归还就是在已销毁对象上调用成员函数 —— 未定义行为，
 *   `域 Alive` 检查发生在解引用之后，救不了。地址稳定只解决了「扩容搬迁」，
 *   没有解决「owner 寿命」。
 *
 * 因此控制块被搬进一个由 `SharedPtr` 管理的独立对象：
 *
 *   - 槽表（facade）持有一份强引用；
 *   - 每个借用租约持有一份强引用；
 *   - 所有者析构后，控制块仍活着，直到最后一个借用归还才释放。
 *
 * 语义边界（有意为之）：
 *
 *   · 本类**不拥有** payload。`Release` 把 payload 交回调用方；借用未归还时先
 *     记入 `pending_released`，归还时再交出。它从不 `delete` 载荷。
 *   · 最后一个强引用析构时若仍有待交出的载荷，表示「所有者先死、借用后还」，
 *     属于违约关闭：本类不伪装成功，而是把载荷指针留在原地（fail-closed，
 *     宁可泄漏也不 double free / UAF），由诊断侧按残留清单处理。
 *
 * 分配失败语义（rh1-slot-exhaustion）：
 *
 *   · `Acquire` 先 `Reserve` 索引容量，再创建控制块，最后登记指针；任一可失败
 *     步骤失败时表状态不变、载荷仍归调用方。
 *   · `Release` 先把槽位预留进空闲表，再失效身份；预留失败 ⇒ 资源仍 Alive、
 *     所有权不变（返回 `Failed`）。
 *   · `Release` 遇到借用时先预留推迟释放表容量，再标记 `release_pending`。
 *
 * 线程契约：拥有者线程（分配/释放/借用发起与归还）。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/type/ManagedArray.h>`。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>

namespace hgl
{
    /// `Release` 的三种结论：成功交出、因借用推迟、失败且状态未变。
    enum class SlotReleaseResult : uint8
    {
        Released = 0,   ///< 身份已失效，载荷已交出（`out_payload` 非空）
        DeferredUses,   ///< 身份已失效，但仍有借用：载荷在最后一次归还时交出
        Failed,         ///< 什么都没变：句柄失效 / 无此槽 / 空闲表预留失败
    };

    /// 借用失败的原因。空租约不能只表现为 `nullptr`（rh2-borrow）。
    enum class BorrowStatus : uint8
    {
        Ok = 0,
        StoreUnavailable,   ///< 没有可用的控制存储（空共享指针）
        InvalidHandle,      ///< 原始身份非法 / kind 不符
        StaleIdentity,      ///< 域、索引、代际、存活任一项不匹配
        Closing,            ///< 注册域已进入关闭（禁止新借用，已有借用仍可归还）
        Released,           ///< 租约已归还（Reset/移动/析构后）；不得继续报告 Ok
    };

    inline const char *GetSlotReleaseResultName(const SlotReleaseResult result) noexcept
    {
        switch (result)
        {
            case SlotReleaseResult::Released:      return "Released";
            case SlotReleaseResult::DeferredUses:  return "DeferredUses";
            case SlotReleaseResult::Failed:        return "Failed";
        }
        return "Unknown";
    }

    template<typename Tag, typename Payload>
    class ResourceControlStore
    {
    public:

        using Handle = ResourceHandle<Tag>;

        /// 只读统计快照（供 `ResourceTelemetryLedger` 采集）
        struct Stats
        {
            uint32 slot_count            = 0;
            uint32 live_count            = 0;
            uint32 free_count            = 0;
            uint32 sealed_count          = 0;
            uint64 total_acquired        = 0;
            uint64 total_released        = 0;
            uint64 stale_resolve_count   = 0;
            uint64 generation_wrap_count = 0;
            uint64 reject_count          = 0;

            uint32 borrowed_count        = 0;
            uint64 borrow_acquired       = 0;
            uint64 borrow_released       = 0;
            uint64 borrow_rejected       = 0;   ///< 全部借用失败
            uint64 borrow_rejected_stale = 0;   ///< 身份不匹配
            uint64 borrow_rejected_closing = 0; ///< 域关闭导致的拒绝
            uint64 blocked_release_count = 0;
            uint64 deferred_released     = 0;
            uint64 unleased_peek_count   = 0;   ///< 无租约裸指针窥探次数（rh2-borrow 逃逸可归因）
        };

        /**
         * 推迟交出的载荷记录。带上槽位索引/代际，因为退役环需要把「借用归还后
         * 才可销毁」的载荷与它的 GPU 提交凭据重新关联 —— 只靠 payload 指针无法
         * 区分同址复用的不同资源。
         */
        struct PendingRelease
        {
            Payload *payload    = nullptr;
            uint32   index      = 0;
            uint32   generation = 0;
        };

    private:

        /// 槽位控制块。地址由 `ManagedArray` 保证稳定（不随索引扩容搬迁）。
        struct Slot
        {
            Payload *payload         = nullptr;
            uint32   generation      = 0;
            uint32   borrow_count    = 0;
            bool     alive           = false;
            bool     sealed          = false; ///< 代际耗尽：永不复用
            bool     release_pending = false; ///< 已请求释放但仍有借用：载荷暂留

            ~Slot() {}
        };

        ManagedArray<Slot> blocks;
        ValueArray<Slot *> slot_index;
        ValueArray<uint32> free_indices;
        ValueArray<PendingRelease> pending_released;

        uint64 domain = 0;
        ResourceDomainRegistry *domain_authority = &GetResourceDomainRegistry();
        uint32 slot_capacity_limit = Handle::MaxSlotCount;

        /// 本表声称的设备代际。解析必须与域记录中的完整值一致（rh1-device-resolve）：
        /// 设备重建换域后，旧表的期望值与新域记录不同，旧句柄一律拒绝。
        uint64 expected_device_generation = 0;

        /// 测试用故障注入：真实 OOM 无法在单测中稳定触发，但「预留失败时状态不变」
        /// 必须被证明。默认全部关闭，生产路径不受影响。
        bool inject_acquire_failure = false;
        bool inject_free_reserve_failure = false;
        bool inject_pending_reserve_failure = false;

        mutable Stats stats;

    public:

        ResourceControlStore() = default;

        /// 控制块存储不复制：复制会产生两套「同一身份」的解析后端。
        ResourceControlStore(const ResourceControlStore &) = delete;
        ResourceControlStore &operator=(const ResourceControlStore &) = delete;

    public:

        bool BindDomain(const uint64 domain_id) noexcept
        {
            if (domain_id == 0)
                return false;

            if (domain != 0)
                return domain == domain_id;

            if (stats.total_acquired != 0)
                return false;

            domain = domain_id;
            return true;
        }

        uint64 GetDomain() const noexcept { return domain; }

        bool SetDomainAuthority(const ResourceDomainRegistry *authority) noexcept
        {
            if (!authority || domain != 0)
                return false;

            domain_authority = const_cast<ResourceDomainRegistry *>(authority);
            return true;
        }

        const ResourceDomainRegistry *GetDomainAuthority() const noexcept
        {
            return domain_authority;
        }

        bool SetSlotCapacityForTesting(const uint32 limit) noexcept
        {
            if (limit == 0 || limit > Handle::MaxSlotCount)
                return false;

            if (stats.total_acquired != 0 || slot_index.GetCount() != 0)
                return false;

            slot_capacity_limit = limit;
            return true;
        }

        uint32 SlotCapacityLimit() const noexcept { return slot_capacity_limit; }

        uint64 ExpectedDeviceGeneration() const noexcept { return expected_device_generation; }

        /// 初次绑定（或设备重建前的重置）：一旦发过身份就拒绝原地改代际。
        bool BindExpectedDeviceGeneration(const uint64 generation) noexcept
        {
            if (stats.total_acquired != 0 && generation != expected_device_generation)
                return false;

            expected_device_generation = generation;
            return true;
        }

        /// 本表视角的设备代际推进（仅测试/设备重建模拟）：不改域记录，
        /// 之后所有旧句柄与新的分配都会被拒绝，必须换新域。
        void AdvanceExpectedDeviceGeneration() noexcept
        {
            ++expected_device_generation;
        }

        /// 域记录中的完整代际是否与本表期望一致。
        bool DeviceGenerationMatches() const noexcept
        {
            if (domain == 0 || !domain_authority)
                return false;

            uint64 recorded = 0;
            if (!domain_authority->GetDeviceGeneration(domain, recorded))
                return false;

            return recorded == expected_device_generation;
        }

        /// 测试专用故障注入（三个独立分配点）。传入 false 恢复。
        void SetFaultInjectionForTesting(const bool acquire_failure,
                                         const bool free_reserve_failure,
                                         const bool pending_reserve_failure) noexcept
        {
            inject_acquire_failure        = acquire_failure;
            inject_free_reserve_failure   = free_reserve_failure;
            inject_pending_reserve_failure = pending_reserve_failure;
        }

        /**
         * 分配槽位。未绑定域 / 载荷为空 / 容量或内存不足 ⇒ 返回无效句柄，
         * 表状态与载荷所有权都不变。
         */
        Handle Acquire(Payload *payload)
        {
            if (!payload || domain == 0)
            {
                ++stats.reject_count;
                return Handle();
            }

            if (domain_authority && !domain_authority->IsAlive(domain))
            {
                ++stats.reject_count;
                return Handle();
            }

            // 设备代际：域记录与期望值不一致（设备重建/跨设备误用）一律拒绝。
            if (!DeviceGenerationMatches())
            {
                ++stats.reject_count;
                return Handle();
            }

            uint32 index = 0;

            // 封存槽只影响它自己：必须继续找下一个可用槽。
            for (;;)
            {
                bool reused = false;

                while (!free_indices.IsEmpty())
                {
                    const int last = free_indices.GetCount() - 1;
                    const uint32 candidate = free_indices[last];

                    free_indices.Delete(last);

                    if (At(static_cast<int>(candidate)).sealed)
                        continue;   // 防御：封存槽不应出现在空闲表

                    index  = candidate;
                    reused = true;
                    break;
                }

                if (!reused)
                {
                    const int count = slot_index.GetCount();

                    if (static_cast<uint32>(count) >= slot_capacity_limit)
                    {
                        ++stats.reject_count;
                        return Handle();
                    }

                    // ① 先预留索引容量：失败 ⇒ 什么都没创建。
                    try
                    {
                        if (inject_acquire_failure)
                            throw int(0);

                        slot_index.Reserve(count + 1);
                    }
                    catch (...)
                    {
                        ++stats.reject_count;
                        return Handle();
                    }

                    // ② 创建控制块：内部对 push_back 失败已做 delete 回滚并重抛。
                    Slot *created = nullptr;
                    try
                    {
                        created = blocks.Create();
                    }
                    catch (...)
                    {
                        ++stats.reject_count;
                        return Handle();
                    }

                    // ③ 索引已有容量，登记不会失败；仍做最后一道防御。
                    try
                    {
                        slot_index.Add(created);
                    }
                    catch (...)
                    {
                        // 极端情况：索引未能登记 ⇒ 控制块必须撤掉，避免半登记。
                        const int last = blocks.GetCount() - 1;
                        if (last >= 0)
                            blocks.DeleteAt(last);

                        ++stats.reject_count;
                        return Handle();
                    }

                    index = static_cast<uint32>(count);
                }

                Slot &slot = At(static_cast<int>(index));

                // 32 位代际；回绕 = 该槽位永久封存，并继续找其它槽。
                const uint32 next = slot.generation + 1u;
                if (next == 0u)
                {
                    slot.sealed          = true;
                    slot.alive           = false;
                    slot.payload         = nullptr;
                    slot.borrow_count    = 0;
                    slot.release_pending = false;

                    ++stats.generation_wrap_count;
                    continue;
                }

                slot.generation      = next;
                slot.payload         = payload;
                slot.alive           = true;
                slot.borrow_count    = 0;
                slot.release_pending = false;

                ++stats.live_count;
                ++stats.total_acquired;

                return Handle::Make(domain, typename Handle::SlotRef{index, slot.generation});
            }
        }

        /**
         * 无租约裸指针窥探的**唯一**入口（rh2-borrow）。
         *
         * 与「借租约」的区别只在于「留痕」：每次调用都计入 `unleased_peek_count`，
         * 使「拿裸指针但不借租约」的生产路径可被逐表归因；它**不**阻止物理回收，
         * 返回值不得跨帧/跨调用持有。需要跨回收点存活时用 `ResourceBorrow`。
         */
        Payload *PeekUnleased(const Handle handle) noexcept
        {
            return const_cast<Payload *>(static_cast<const ResourceControlStore *>(this)->PeekUnleased(handle));
        }

        const Payload *PeekUnleased(const Handle handle) const noexcept
        {
            ++stats.unleased_peek_count;
            return Resolve(handle);
        }

        bool IsAlive(const Handle handle) const noexcept
        {
            return ResolveSlot(handle) != nullptr;
        }

        /**
         * 带原因的借用（rh2-borrow）。
         *
         * 与 `Resolve` 的区别：借用会在槽位上记一次租约，释放/关闭时载荷必须
         * 等到最后一次归还才能交还。失败必须能区分「身份过期」与「域正在关闭」，
         * 否则上层只能看到一个无法归因的空指针。
         */
        BorrowStatus TryBorrow(const Handle handle, Payload *&out_payload) noexcept
        {
            out_payload = nullptr;

            if (!handle.IsValid() || !handle.IsKindOfTag())
            {
                ++stats.borrow_rejected;
                ++stats.borrow_rejected_stale;
                return BorrowStatus::InvalidHandle;
            }

            if (domain == 0 || handle.Domain() != domain)
            {
                ++stats.borrow_rejected;
                ++stats.borrow_rejected_stale;
                return BorrowStatus::StaleIdentity;
            }

            // 关闭中的域禁止新借用：已有借用可继续读、可归还，但不能新增。
            if (domain_authority && !domain_authority->IsAlive(domain))
            {
                ++stats.borrow_rejected;
                ++stats.borrow_rejected_closing;
                return BorrowStatus::Closing;
            }

            if (!DeviceGenerationMatches())
            {
                ++stats.borrow_rejected;
                ++stats.borrow_rejected_stale;
                return BorrowStatus::StaleIdentity;
            }

            const uint32 index = handle.Index();
            if (static_cast<int>(index) >= SlotCount())
            {
                ++stats.borrow_rejected;
                ++stats.borrow_rejected_stale;
                return BorrowStatus::StaleIdentity;
            }

            Slot *slot = &At(static_cast<int>(index));

            if (slot->generation != handle.Generation() || !slot->alive || !slot->payload)
            {
                ++stats.borrow_rejected;
                ++stats.borrow_rejected_stale;
                return BorrowStatus::StaleIdentity;
            }

            ++slot->borrow_count;
            ++stats.borrow_acquired;
            ++stats.borrowed_count;

            out_payload = slot->payload;
            return BorrowStatus::Ok;
        }

        Payload *Borrow(const Handle handle)
        {
            Payload *payload = nullptr;

            if (TryBorrow(handle, payload) != BorrowStatus::Ok)
                return nullptr;

            return payload;
        }

        /**
         * 登记事务的槽表侧准备（rh2-registry-commit）。
         *
         * 只预留空闲表容量，不分配身份、不改变任何槽位；失败时调用方无需回滚。
         * 之后 `Acquire` 的容量前提已满足，提交阶段不再承担扩容失败风险。
         */
        bool ReserveSlotCapacityForRegistration() noexcept
        {
            return ReserveOneFreeSlot();
        }

        /**
         * 归还一次借用。若该槽位已请求释放且这是最后一次借用，载荷被移入
         * `pending_released`，由所有者 `TakePendingReleased` 取走并销毁。
         *
         * 不分配：`Release` 在标记 `release_pending` 前已预留了推迟释放表容量。
         */
        bool ReturnBorrow(const Handle handle) noexcept
        {
            Slot *slot = FindSlotByIdentity(handle);
            if (!slot || slot->borrow_count == 0)
            {
                ++stats.reject_count;
                return false;
            }

            --slot->borrow_count;
            ++stats.borrow_released;
            if (stats.borrowed_count > 0)
                --stats.borrowed_count;

            if (slot->borrow_count == 0 && slot->release_pending)
                CompletePendingRelease(*slot, handle.Index());

            return true;
        }

        void TakePendingReleased(ValueArray<Payload *> &out)
        {
            for (int i = 0; i < pending_released.GetCount(); ++i)
                out.Add(pending_released[i].payload);

            pending_released.Clear();
        }

        /// 取走完整记录（含槽位索引/代际），供退役环重新关联提交凭据。
        void TakePendingReleaseRecords(ValueArray<PendingRelease> &out)
        {
            for (int i = 0; i < pending_released.GetCount(); ++i)
                out.Add(pending_released[i]);

            pending_released.Clear();
        }

        /// 完整记录的只读视图（诊断；不消费）。
        const ValueArray<PendingRelease> &PeekPendingReleases() const noexcept
        {
            return pending_released;
        }

        uint32 BorrowedSlotCount() const noexcept
        {
            uint32 count = 0;
            for (int i = 0; i < SlotCount(); ++i)
                if (At(i).borrow_count != 0)
                    ++count;

            return count;
        }

        /// 是否仍有借用未归还（`TryClose` 的准入判据）。
        bool HasOutstandingBorrows() const noexcept { return BorrowedSlotCount() != 0; }

        /**
         * 让句柄立即失效并交出载荷。三态结论见 `SlotReleaseResult`。
         *
         * 失败（句柄无效 / 空闲表预留失败）时**资源仍 Alive、所有权不变**。
         */
        SlotReleaseResult ReleaseSlot(const Handle handle, Payload *&out_payload) noexcept
        {
            out_payload = nullptr;

            Slot *slot = ResolveSlot(handle);
            if (!slot)
            {
                ++stats.reject_count;
                return SlotReleaseResult::Failed;
            }

            // 预留在任何状态变更之前：失败 ⇒ 什么都没变。
            if (!ReserveOneFreeSlot())
                return SlotReleaseResult::Failed;

            slot->alive = false;
            if (stats.live_count > 0)
                --stats.live_count;
            ++stats.total_released;

            if (slot->borrow_count != 0)
            {
                if (!ReserveOnePendingRelease())
                {
                    // 借用存在但推迟表预留失败：把身份恢复成 Alive，保持所有权不变。
                    slot->alive = true;
                    ++stats.live_count;
                    --stats.total_released;
                    return SlotReleaseResult::Failed;
                }

                slot->release_pending = true;
                ++stats.blocked_release_count;
                return SlotReleaseResult::DeferredUses;
            }

            out_payload      = slot->payload;
            slot->payload    = nullptr;

            if (!slot->sealed)
                PushFreeSlot(handle.Index());

            return SlotReleaseResult::Released;
        }

        /// 兼容包装：只在 `Released` 时返回载荷，其余（推迟/失败）返回 nullptr。
        Payload *Release(const Handle handle) noexcept
        {
            Payload *payload = nullptr;
            if (ReleaseSlot(handle, payload) == SlotReleaseResult::Released)
                return payload;

            return nullptr;
        }

        Stats GetStats() const noexcept
        {
            Stats snapshot = stats;
            snapshot.slot_count = static_cast<uint32>(slot_index.GetCount());
            snapshot.free_count = 0;

            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (!slot.alive && !slot.sealed && !slot.release_pending)
                    ++snapshot.free_count;
            }

            snapshot.sealed_count = 0;
            for (int i = 0; i < SlotCount(); ++i)
                if (At(i).sealed)
                    ++snapshot.sealed_count;

            return snapshot;
        }

        Handle FindHandle(const Payload *payload) const noexcept
        {
            if (!payload || domain == 0)
                return Handle();

            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (slot.alive && slot.payload == payload)
                    return Handle::Make(domain,
                        typename Handle::SlotRef{static_cast<uint32>(i), slot.generation});
            }

            return Handle();
        }

        template<typename Predicate>
        Handle FindIf(Predicate &&pred) const noexcept
        {
            if (domain == 0)
                return Handle();

            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (!slot.alive || !slot.payload)
                    continue;

                if (pred(*slot.payload))
                    return Handle::Make(domain,
                        typename Handle::SlotRef{static_cast<uint32>(i), slot.generation});
            }

            return Handle();
        }

        /**
         * 让**全部**句柄立即失效。不交出载荷：调用方按自己的销毁顺序处置。
         * 有外部借用的槽位走 `release_pending`。
         *
         * 空闲表/推迟表预留失败只会让对应槽位无法复用（安全但占位），不会让
         * 身份继续可解析，也不会丢载荷。
         */
        void InvalidateAll() noexcept
        {
            for (int i = 0; i < SlotCount(); ++i)
            {
                Slot &slot = At(i);
                if (!slot.alive)
                    continue;

                slot.alive = false;

                if (stats.live_count > 0)
                    --stats.live_count;

                ++stats.total_released;

                if (slot.borrow_count != 0)
                {
                    slot.release_pending = true;
                    ++stats.blocked_release_count;

                    if (!ReserveOnePendingRelease())
                    {
                        // 预留失败：载荷仍留在槽位里（不丢），只是无法自动交出。
                        ++stats.reject_count;
                    }
                    continue;
                }

                slot.payload = nullptr;

                if (!slot.sealed)
                    PushFreeSlot(static_cast<uint32>(i));
            }
        }

        uint32 Capacity() const noexcept { return static_cast<uint32>(slot_index.GetCount()); }

        void TakeAllAlive(ValueArray<Payload *> &out) const
        {
            for (int i = 0; i < SlotCount(); ++i)
                if (At(i).alive && At(i).payload)
                    out.Add(At(i).payload);
        }

        bool SetFreeSlotGenerationForTesting(const uint32 index,
                                             const uint32 generation) noexcept
        {
            if (static_cast<int>(index) >= SlotCount())
                return false;

            Slot &slot = At(static_cast<int>(index));
            if (slot.alive || slot.sealed || slot.borrow_count != 0 || slot.release_pending)
                return false;

            slot.generation = generation & Handle::GenerationMask;
            return true;
        }

    private:

        /**
         * 解析核心：只供本类的计数入口（`PeekUnleased` / `TryBorrow`）与友元槽表使用。
         *
         * 刻意放在 private：取得裸指针必须经过 `PeekUnleased` 留痕，或经过 `TryBorrow`
         * 拿租约（rh2-borrow）。不允许存在「静默解析、不计数、不推迟回收」的第二条路。
         */
        Payload *Resolve(const Handle handle)
        {
            const Payload *resolved = static_cast<const ResourceControlStore *>(this)->Resolve(handle);
            return const_cast<Payload *>(resolved);
        }

        const Payload *Resolve(const Handle handle) const
        {
            const Slot *slot = ResolveSlot(handle);
            if (!slot)
            {
                ++stats.stale_resolve_count;
                return nullptr;
            }

            return slot->payload;
        }

        int SlotCount() const noexcept { return slot_index.GetCount(); }

        Slot &At(const int i) noexcept { return *slot_index[i]; }
        const Slot &At(const int i) const noexcept { return *slot_index[i]; }

        Slot *FindSlotByIdentity(const Handle handle) noexcept
        {
            if (!handle.IsValid() || !handle.IsKindOfTag())
                return nullptr;

            if (domain == 0 || handle.Domain() != domain)
                return nullptr;

            const uint32 index = handle.Index();
            if (static_cast<int>(index) >= SlotCount())
                return nullptr;

            Slot *slot = &At(static_cast<int>(index));
            if (slot->generation != handle.Generation())
                return nullptr;

            return slot;
        }

        Slot *ResolveSlot(const Handle handle) noexcept
        {
            if (!handle.IsValid() || !handle.IsKindOfTag())
                return nullptr;

            if (domain == 0 || handle.Domain() != domain)
                return nullptr;

            // 域权威：注册域关闭/设备重建后，本表即便还活着也不得再解析旧身份。
            if (domain_authority && !domain_authority->IsAlive(domain))
                return nullptr;

            // 完整设备代际必须与域记录一致；不一致 = 旧设备/跨设备句柄。
            if (!DeviceGenerationMatches())
                return nullptr;

            const uint32 index = handle.Index();
            if (static_cast<int>(index) >= SlotCount())
                return nullptr;

            Slot *slot = &At(static_cast<int>(index));

            if (!slot->alive || !slot->payload)
                return nullptr;

            if (slot->generation != handle.Generation())
                return nullptr;

            return slot;
        }

        const Slot *ResolveSlot(const Handle handle) const noexcept
        {
            return const_cast<ResourceControlStore *>(this)->ResolveSlot(handle);
        }

        bool ReserveOneFreeSlot() noexcept
        {
            try
            {
                if (inject_free_reserve_failure)
                    throw int(0);

                free_indices.Reserve(free_indices.GetCount() + 1);
                return true;
            }
            catch (...)
            {
                ++stats.reject_count;
                return false;
            }
        }

        bool ReserveOnePendingRelease() noexcept
        {
            try
            {
                if (inject_pending_reserve_failure)
                    throw int(0);

                pending_released.Reserve(pending_released.GetCount() + 1);
                return true;
            }
            catch (...)
            {
                ++stats.reject_count;
                return false;
            }
        }

        /// 只在容量已预留后调用（`ReserveOneFreeSlot`）。
        void PushFreeSlot(const uint32 index) noexcept
        {
            try
            {
                free_indices.Add(index);
            }
            catch (...)
            {
                // 容量已预留仍失败属极端情况：槽位不复用（占位），但身份已失效。
                ++stats.reject_count;
            }
        }

        /// 最后一次借用归还：把载荷移入推迟释放表，并回收槽位。
        void CompletePendingRelease(Slot &slot, const uint32 index) noexcept
        {
            if (slot.payload)
            {
                try
                {
                    pending_released.Add(PendingRelease{slot.payload, index, slot.generation});
                }
                catch (...)
                {
                    // 预留容量下不应发生；保留 release_pending 与载荷，宁可等待。
                    ++stats.reject_count;
                    return;
                }
            }

            slot.payload         = nullptr;
            slot.release_pending = false;

            if (!slot.sealed)
                PushFreeSlot(index);

            ++stats.deferred_released;
        }
    };
}//namespace hgl
