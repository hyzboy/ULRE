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
#include <hgl/sync/Atomic.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/UnorderedMap.h>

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

        /// 借用归还钩子：最后一份借用归还且载荷已交回推迟表时调用。
        using BorrowReturnHook = void (*)(void *user);

        /// 归还热路径单次最多重跑钩子的轮数；跑满后置待收敛标记，由所有者入口继续。
        static constexpr uint32 kBorrowHookRounds = 4;

        /// 所有者主动收敛（关闭/泵动）单次最多运行的钩子轮数。
        static constexpr uint32 kDrainRoundLimit = 64;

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
            uint64 pending_release_stalled = 0; ///< 最后一次借用已还但载荷未能入表，等重试
            uint64 borrow_hook_backlog   = 0;   ///< 归还钩子跑满轮数仍有可结算工作
            uint64 drain_blocked_no_hook = 0;   ///< 有可结算工作但无钩子/重入：阻塞保责，等所有者装钩子
            uint64 drain_rounds_total    = 0;   ///< 所有者入口累计真正执行的钩子轮数
            uint64 unleased_peek_count   = 0;   ///< 无租约裸指针窥探次数（rh2-borrow 逃逸可归因）

            // ── 两阶段登记（rh2-registry-commit）──────────────────────────
            uint32 reserved_count           = 0; ///< 已预留未提交的登记槽
            uint64 registration_prepared    = 0;
            uint64 registration_committed   = 0;
            uint64 registration_cancelled   = 0;
            uint64 registration_rejected    = 0; ///< 预留/提交被否决（授权、设备、容量、内存）
        };

        /**
         * 登记预留凭据（rh2-registry-commit）。
         *
         * Prepare 阶段真实占下索引与控制块后交出的凭据；Commit/Cancel 只认它。
         * 预留槽既不在空闲表里也不 alive：`Acquire` 拿不到它，`Resolve`/`TryBorrow`
         * 也解析不到它 —— 在途登记对外完全不可见。
         */
        struct RegistrationReservation
        {
            uint32 index      = 0;
            uint32 generation = 0;
            bool   valid      = false;

            /// 失败归因：true = 拥有授权/设备代际/域无效（准入否决），
            /// false = 容量或内存不足。供上层区分「不可登记」与「暂时挤不下」。
            bool admission_failed = false;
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
            bool     reserved        = false; ///< 登记已预留未提交：不可解析、不可复用

            ~Slot() {}
        };

        ManagedArray<Slot> blocks;
        ValueArray<Slot *> slot_index;
        ValueArray<uint32> free_indices;
        ValueArray<PendingRelease> pending_released;
        UnorderedMap<const void *, uint32> payload_index;   ///< 存活载荷 → 槽位下标（FindHandle O(1) 快路径）

        uint32 derived_free_count   = 0;
        uint32 derived_sealed_count = 0;

        static bool SlotCountsAsFree(const Slot &slot) noexcept
        {
            return !slot.alive && !slot.sealed && !slot.release_pending && !slot.reserved;
        }

        void UpdateDerivedStatsForSlot(const bool was_free, const bool was_sealed, const Slot &slot) noexcept
        {
            const bool now_free = SlotCountsAsFree(slot);
            const bool now_sealed = slot.sealed;

            if (was_free != now_free)
            {
                if (now_free)
                    ++derived_free_count;
                else if (derived_free_count > 0)
                    --derived_free_count;
            }

            if (was_sealed != now_sealed)
            {
                if (now_sealed)
                    ++derived_sealed_count;
                else if (derived_sealed_count > 0)
                    --derived_sealed_count;
            }
        }

        void IndexPayload(const Payload *payload, const uint32 index) noexcept
        {
            if (!payload)
                return;

            try
            {
                payload_index.Add(static_cast<const void *>(payload), index);
            }
            catch (...)
            {
            }
        }

        void UnindexPayload(const Payload *payload) noexcept
        {
            if (!payload)
                return;

            try
            {
                payload_index.DeleteByKey(static_cast<const void *>(payload));
            }
            catch (...)
            {
            }
        }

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
        bool inject_pending_commit_failure = false;   ///< 模拟「已预留但入表失败」

        /// 最后一份借用归还并交出载荷时调用（在归还线程执行，不得分配）。
        /// 用于让所有者在「借用归还」这一事实发生时立即收割，不依赖后续帧。
        BorrowReturnHook borrow_return_hook = nullptr;
        void *borrow_return_user = nullptr;

        /// 钩子重入保护：钩子内部又归还同一表的借用时，不得递归触发钩子。
        bool invoking_borrow_hook = false;

        /// 热路径跑满轮数后仍有余量：所有者入口必须调用 DrainSettleableWork()。
        bool drain_pending = false;

        mutable Stats stats;

        /**
         * 槽表 facade 是否仍在世（rh-p1c-table-lifetime）。
         *
         * 为什么不能拿「存储还活着」当「表还活着」：本对象**故意**比 facade 活得久 ——
         * 每个借用租约都持一份强引用，属主析构后仍要能归还（见 `ResourceBorrow`）。
         * 于是「弱引用提升成功」只证明了控制块内存有效，完全没有证明包裹它的那张
         * `GenerationalSlotMap` 还没被析构。遥测按前者判定就会在已析构的 facade 上
         * 取统计（悬空读）。
         *
         * 本标志把两件事拆开：由 facade 构造时打开、facade 析构的**第一句**关闭（先于
         * 任何成员销毁），因此它精确等价于「facade 对象仍在世」。
         *
         * 用原子量：写在属主线程（析构），读可能在账本/诊断线程，避免形式化数据竞争。
         * 它只保证**内存寿命**，不串行化槽位内容 —— 统计读写仍受「属主线程单写」契约约束。
         */
        atom_bool table_lifetime_open {false};

    public:

        ResourceControlStore() = default;

        /// 控制块存储不复制：复制会产生两套「同一身份」的解析后端。
        ResourceControlStore(const ResourceControlStore &) = delete;
        ResourceControlStore &operator=(const ResourceControlStore &) = delete;

    public:

        // ── 槽表寿命凭据（rh-p1c-table-lifetime）─────────────────────────────
        //
        // 只有 facade 能打开/关闭它：控制存储独立存在（被借用或观察者持有）时恒为关闭，
        // 表示「这份存储此刻不代表任何在世槽表」。读取方据此取得**同步读取租约**：
        // 提升强引用 + 判定本标志，两者都成立才可读，且读的是被强引用钉住的存储本体，
        // 不再解引用 facade 地址 —— 检查与使用作用在同一对象上，不存在
        // check-then-destroy 的窗口。
        //
        // 契约：`OpenTableLifetime()` 只由 `GenerationalSlotMap` 构造调用；
        //       `EndTableLifetime()` 只由其析构第一句调用。其余一律不得改动。

        /// 打开槽表在世标志（facade 构造）。
        void OpenTableLifetime() noexcept
        {
            table_lifetime_open.store(true, std::memory_order_release);
        }

        /// 关闭槽表在世标志（facade 析构第一句，先于成员销毁）。
        void EndTableLifetime() noexcept
        {
            // 所有者（钩子的 user）通常与槽表一同销毁：表结束之后归还的借用只会
            // 打到存储本体，不能再回调一个可能已经不存在的所有者。因此在这里
            // 卸掉钩子 —— 责任仍留在存储里，由所有者**在此之前**完成收割。
            borrow_return_hook = nullptr;
            borrow_return_user = nullptr;

            table_lifetime_open.store(false, std::memory_order_release);
        }

        /// 槽表 facade 是否仍在世；false ⇒ 不得再按表读取统计。
        bool IsTableAlive() const noexcept
        {
            return table_lifetime_open.load(std::memory_order_acquire);
        }

        /**
         * 设置借用归还钩子。
         *
         * **钩子在「归还借用的那个线程」上同步执行**，不是由所有者择机调用。
         * 因此：安装者必须保证借用只在其所有者线程归还（与本类的线程契约一致）；
         * 钩子只能做与该线程相符的事情，不能假装自己运行在别的线程上。钩子不得分配。
         *
         * 只在最后一份借用归还**且载荷确实进入推迟表**后触发；载荷未能入表时
         * （容量失败）责任保留，由 `RetryPendingReleases()` 在下次入口重试，
         * 期间不误报“已可收割”。
         *
         * 钩子内部再归还借用不会递归触发，但那次归还会产生新的待收割项。归还热路径
         * 只重跑有界的 `kBorrowHookRounds` 轮；跑满仍有余量时计 `borrow_hook_backlog`
         * 并置待收敛标记，由 `DrainSettleableWork()`（所有者入口/关闭路径）继续，
         * 不依赖后续帧。
         */
        void SetBorrowReturnHook(BorrowReturnHook hook, void *user) noexcept
        {
            borrow_return_hook = hook;
            borrow_return_user = user;
        }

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

        /// 测试专用故障注入（各独立分配点）。传入 false 恢复。
        void SetFaultInjectionForTesting(const bool acquire_failure,
                                         const bool free_reserve_failure,
                                         const bool pending_reserve_failure,
                                         const bool pending_commit_failure = false) noexcept
        {
            inject_acquire_failure        = acquire_failure;
            inject_free_reserve_failure   = free_reserve_failure;
            inject_pending_reserve_failure = pending_reserve_failure;
            inject_pending_commit_failure  = pending_commit_failure;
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

            // 一次域查找同时校验 Alive 与完整设备代际（原实现分两次线性扫描）。
            if (!domain_authority
                || !domain_authority->IsAliveWithDeviceGeneration(domain, expected_device_generation))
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

                    ++derived_free_count;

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
                            blocks.DeleteOwnedElementAtPosition(last);

                        if (derived_free_count > 0)
                            --derived_free_count;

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
                    const bool was_free = SlotCountsAsFree(slot);
                    const bool was_sealed = slot.sealed;

                    if (slot.payload)
                        UnindexPayload(slot.payload);
                    slot.sealed          = true;
                    slot.alive           = false;
                    slot.payload         = nullptr;
                    slot.borrow_count    = 0;
                    slot.release_pending = false;

                    UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
                    ++stats.generation_wrap_count;
                    continue;
                }

                {
                    const bool was_free = SlotCountsAsFree(slot);
                    const bool was_sealed = slot.sealed;

                    slot.generation      = next;
                    slot.payload         = payload;
                    slot.alive           = true;
                    slot.borrow_count    = 0;
                    slot.release_pending = false;

                    UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
                }

                ++stats.live_count;
                ++stats.total_acquired;
                IndexPayload(payload, index);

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

            // 关闭中的域禁止新借用；一次域查找同时校验 Alive 与完整设备代际。
            if (!domain_authority)
            {
                ++stats.borrow_rejected;
                ++stats.borrow_rejected_stale;
                return BorrowStatus::StaleIdentity;
            }

            if (!domain_authority->IsAliveWithDeviceGeneration(domain, expected_device_generation))
            {
                ++stats.borrow_rejected;

                if (!domain_authority->IsAlive(domain))
                {
                    ++stats.borrow_rejected_closing;
                    return BorrowStatus::Closing;
                }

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
         * 登记事务的槽表侧容量预留（兼容入口）。
         *
         * 只预留空闲表容量，不分配身份、不改变任何槽位；失败时调用方无需回滚。
         * 真正的两阶段登记请用 `ReserveRegistration`：它把索引/控制块/授权准入
         * 全部前移，提交阶段才不会承担扩容失败风险。
         */
        bool ReserveSlotCapacityForRegistration() noexcept
        {
            return ReserveOneFreeSlot();
        }

        /**
         * 登记事务的槽表侧**真实预留**（rh2-registry-commit）。
         *
         * 与 `ReserveSlotCapacityForRegistration` 的区别：这里把索引、控制块、
         * 代际、拥有授权与设备代际准入全部做完，槽位进入 `reserved` 态。
         * 之后 `CommitRegistration` 只翻标志与计数，不再承担任何分配失败风险。
         *
         * 失败 ⇒ 返回无效凭据，既有身份/计数一字未动（只可能多出空闲表容量）。
         */
        RegistrationReservation ReserveRegistration(Payload *payload)
        {
            RegistrationReservation reservation;

            if (!payload || domain == 0)
            {
                ++stats.registration_rejected;
                reservation.admission_failed = true;
                return reservation;
            }

            // 拥有授权与设备代际在**准备**阶段裁决：提交阶段不得再做准入判断。
            if (!domain_authority
                || !domain_authority->IsAliveWithDeviceGeneration(domain, expected_device_generation))
            {
                ++stats.registration_rejected;
                reservation.admission_failed = true;
                return reservation;
            }

            // 先为「取消/归还」预留一个空闲位：Cancel 因此不分配。
            // 放在最前面，失败时后面的索引/控制块一个都没碰。
            if (!ReserveOneFreeSlot())
            {
                ++stats.registration_rejected;
                return reservation;
            }

            uint32 index = 0;

            for (;;)
            {
                bool reused = false;

                while (!free_indices.IsEmpty())
                {
                    const int last = free_indices.GetCount() - 1;
                    const uint32 candidate = free_indices[last];

                    free_indices.Delete(last);

                    const Slot &probe = At(static_cast<int>(candidate));
                    if (probe.sealed || probe.reserved)
                        continue;   // 防御：这两类槽都不应出现在空闲表

                    index  = candidate;
                    reused = true;
                    break;
                }

                if (!reused)
                {
                    const int count = slot_index.GetCount();

                    if (static_cast<uint32>(count) >= slot_capacity_limit)
                    {
                        ++stats.registration_rejected;
                        return reservation;
                    }

                    try
                    {
                        if (inject_acquire_failure)
                            throw int(0);

                        slot_index.Reserve(count + 1);
                    }
                    catch (...)
                    {
                        ++stats.registration_rejected;
                        return reservation;
                    }

                    Slot *created = nullptr;
                    try
                    {
                        created = blocks.Create();
                    }
                    catch (...)
                    {
                        ++stats.registration_rejected;
                        return reservation;
                    }

                    ++derived_free_count;

                    try
                    {
                        slot_index.Add(created);
                    }
                    catch (...)
                    {
                        const int last = blocks.GetCount() - 1;
                        if (last >= 0)
                            blocks.DeleteOwnedElementAtPosition(last);

                        if (derived_free_count > 0)
                            --derived_free_count;

                        ++stats.registration_rejected;
                        return reservation;
                    }

                    index = static_cast<uint32>(count);
                }

                Slot &slot = At(static_cast<int>(index));

                const uint32 next = slot.generation + 1u;
                if (next == 0u)
                {
                    const bool was_free = SlotCountsAsFree(slot);
                    const bool was_sealed = slot.sealed;

                    if (slot.payload)
                        UnindexPayload(slot.payload);
                    slot.sealed          = true;
                    slot.alive           = false;
                    slot.reserved        = false;
                    slot.payload         = nullptr;
                    slot.borrow_count    = 0;
                    slot.release_pending = false;

                    UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
                    ++stats.generation_wrap_count;
                    continue;
                }

                {
                    const bool was_free = SlotCountsAsFree(slot);
                    const bool was_sealed = slot.sealed;

                    slot.generation      = next;
                    slot.payload         = payload;
                    slot.alive           = false;
                    slot.reserved        = true;
                    slot.borrow_count    = 0;
                    slot.release_pending = false;

                    UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
                }

                ++stats.reserved_count;
                ++stats.registration_prepared;

                reservation.index      = index;
                reservation.generation = slot.generation;
                reservation.valid      = true;
                return reservation;
            }
        }

        /**
         * 提交预留（rh2-registry-commit）：**不分配**。
         *
         * 唯一的非成功路径是「准备与提交之间域被关闭 / 设备换代」——那是生命周期
         * 否决而非分配失败，此时就地取消预留，绝不在死域里发出可解析身份。
         */
        Handle CommitRegistration(const RegistrationReservation &reservation) noexcept
        {
            Slot *slot = FindReservedSlot(reservation);

            if (!slot)
            {
                ++stats.registration_rejected;
                return Handle();
            }

            if (!domain_authority
                || !domain_authority->IsAliveWithDeviceGeneration(domain, expected_device_generation))
            {
                CancelReservedSlot(*slot, reservation.index);
                ++stats.registration_rejected;
                return Handle();
            }

            slot->reserved = false;
            slot->alive    = true;

            if (stats.reserved_count > 0)
                --stats.reserved_count;

            ++stats.live_count;
            ++stats.total_acquired;
            ++stats.registration_committed;
            IndexPayload(slot->payload, reservation.index);

            return Handle::Make(domain,
                typename Handle::SlotRef{reservation.index, slot->generation});
        }

        /// 取消预留（rh2-registry-commit）：**不分配**，载荷所有权交回调用方。
        void CancelRegistration(const RegistrationReservation &reservation) noexcept
        {
            Slot *slot = FindReservedSlot(reservation);
            if (!slot)
                return;

            CancelReservedSlot(*slot, reservation.index);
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

            bool became_ready = false;

            if (slot->borrow_count == 0 && slot->release_pending)
            {
                if (!CompletePendingRelease(*slot, handle.Index()))
                {
                    // 载荷未能入表：责任保留在槽位（`release_pending` + 载荷都还在）。
                    // 借用本身确实已归还，所以返回 true，但**绝不能**在这里触发钩子
                    // 假装已可收割。本次仍要继续尝试别的槽位（见下面的重试）。
                    ++stats.pending_release_stalled;
                }
                else
                {
                    became_ready = true;
                }
            }

            // 任何一次真实归还都是重试点：入表失败的槽位不能只等所有者显式调用
            // `RetryPendingReleases()` —— 没有后续帧时就等于永久滞留。
            // 从未发生过入表失败时不付这份代价（计数单调，只会漏掉「没失败过」）。
            uint32 retried = 0;

            if (stats.pending_release_stalled != 0)
                retried = RetryPendingReleases();

            if (!became_ready && retried == 0)
                return true;

            // 载荷已交回推迟表：通知所有者立即收割（无后续帧也能收敛）。
            //
            // 钩子内部可能又归还另一份借用（例如收割时销毁了别的载荷），
            // 那次归还会因为重入标志而**不再**触发钩子。若就此收手，新产生的
            // 待收割项要等到下一次外部入口才被处理 —— 没有后续帧时就是永远。
            // 所以这里在受限轮数内重复调用，直到没有可结算的工作为止。
            if (borrow_return_hook && !invoking_borrow_hook)
            {
                invoking_borrow_hook = true;

                for (uint32 round = 0; round < kBorrowHookRounds; ++round)
                {
                    borrow_return_hook(borrow_return_user);

                    if (!HasSettleableWork())
                        break;

                    if (round + 1 == kBorrowHookRounds)
                    {
                        // 热路径到此为止：标记待收敛，所有者下一次入口或关闭路径
                        // 用 DrainSettleableWork() 继续，不把责任留给“下一帧”。
                        drain_pending = true;
                        ++stats.borrow_hook_backlog;
                    }
                }

                invoking_borrow_hook = false;
            }

            return true;
        }

        /**
         * 是否还有「可结算但尚未交给所有者」的工作：推迟表非空，或存在
         * `release_pending && borrow_count == 0` 的槽位。
         *
         * 判定只读，不改动任何责任；用于让归还钩子知道自己是否真的收干净了。
         */
        bool HasSettleableWork() const noexcept
        {
            if (pending_released.GetCount() != 0)
                return true;

            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (!slot.alive && slot.release_pending && slot.borrow_count == 0)
                    return true;
            }

            return false;
        }

        /// 是否还有热路径没能收敛的工作（所有者入口应调用 DrainSettleableWork）。
        bool NeedsDrain() const noexcept { return drain_pending; }

        /**
         * 由所有者主动收敛：重试入表失败，并反复运行归还钩子直到没有可结算工作。
         *
         * 供关闭/泵动等**不依赖后续帧**的路径使用。热路径只跑固定轮数，跑满后置
         * 待收敛标记；本方法在 `kDrainRoundLimit` 内继续推进。重入调用（钩子内部）
         * 只置标记并返回 0，不递归。
         *
         * 返回的是**真正执行过的钩子轮数**（不是「循环变量」）：只跑了一轮再退出
         * 就必须返回 1，否则调用方无法区分「没干活」与「干了一点」。没有钩子或
         * 处于重入时计 `drain_blocked_no_hook` 并保留 `NeedsDrain()`，即「明确报告
         * 阻塞并保责」，绝不把责任静默丢掉，也不假装已经收敛。
         *
         * @return 实际运行的钩子轮数；无待收敛工作时为 0
         */
        uint32 DrainSettleableWork() noexcept
        {
            if (!HasSettleableWork())
            {
                drain_pending = false;
                return 0;
            }

            if (!borrow_return_hook || invoking_borrow_hook)
            {
                // 阻塞而非完成：责任仍在（HasSettleableWork 为真），标记留给 owner。
                drain_pending = true;
                ++stats.drain_blocked_no_hook;
                return 0;
            }

            invoking_borrow_hook = true;

            uint32 rounds = 0;

            for (; rounds < kDrainRoundLimit; )
            {
                // 先给「入表失败」的槽位一次机会，再让所有者收割。
                RetryPendingReleases();
                borrow_return_hook(borrow_return_user);

                ++rounds;   // 这一轮真的跑过了，必须计入

                if (!HasSettleableWork())
                    break;
            }

            invoking_borrow_hook = false;
            drain_pending = HasSettleableWork();

            stats.drain_rounds_total += rounds;

            if (drain_pending)
                ++stats.borrow_hook_backlog;

            return rounds;
        }

        /**
         * 重试「借用已全部归还、但载荷未能进入推迟表」的槽位。
         *
         * 只需在所有者线程调用。返回本次真正结算的槽数。没有这个入口时，一次
         * 入表失败会让槽位永久停在 `release_pending && borrow_count == 0`，
         * 既不会回收也不再触发归还钩子 —— 责任被静默扣住。
         */
        uint32 RetryPendingReleases() noexcept
        {
            uint32 settled = 0;

            for (int i = 0; i < SlotCount(); ++i)
            {
                Slot &slot = At(i);
                if (slot.alive || !slot.release_pending || slot.borrow_count != 0)
                    continue;

                if (CompletePendingRelease(slot, static_cast<uint32>(i)))
                    ++settled;
            }

            return settled;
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

        /// 只读列举可解析的在世身份；回调不得修改本存储。
        template<typename Visitor>
        void VisitAliveHandles(Visitor &&fn) const noexcept
        {
            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (!slot.alive || !slot.payload)
                    continue;

                const Handle handle = Handle::Make(domain,
                    typename Handle::SlotRef{static_cast<uint32>(i), slot.generation});
                if (IsAlive(handle))
                    fn(handle);
            }
        }

        /// 诊断遍历当前仍有未归还借用的槽位（只读，不计入 unleased_peek）。
        template<typename Visitor>
        void VisitBorrowedSlots(Visitor &&fn) const noexcept
        {
            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (slot.borrow_count == 0)
                    continue;

                Handle h = Handle::Make(domain, typename Handle::SlotRef{static_cast<uint32>(i), slot.generation});
                fn(h, slot.payload, slot.borrow_count, slot.alive, slot.release_pending);
            }
        }

        /**
         * 诊断遍历「身份已失效、但载荷仍挂在槽位上」的条目（只读）。
         *
         * 这里**不再按借用数过滤**：借用已全部归还、载荷却因入表失败仍留在槽位
         * 的情况，正是最需要被看见的责任；只遍历有借用的槽位会漏掉它。
         *
         * @param fn (Handle, Payload *, borrow_count)
         */
        template<typename Visitor>
        void VisitPendingReleaseSlots(Visitor &&fn) const noexcept
        {
            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (slot.alive || !slot.release_pending)
                    continue;

                Handle h = Handle::Make(domain, typename Handle::SlotRef{static_cast<uint32>(i), slot.generation});
                fn(h, slot.payload, slot.borrow_count);
            }
        }

        /// 是否仍有借用未归还（`TryClose` 的准入判据）。
        bool HasOutstandingBorrows() const noexcept { return BorrowedSlotCount() != 0; }

        /// 推迟表中尚未被收割的载荷数（只读；指标采集用，不得用消费式接口代替）。
        uint32 PendingReleaseCount() const noexcept
        {
            return static_cast<uint32>(pending_released.GetCount());
        }

        /**
         * 身份已失效、释放已请求，但载荷仍挂在槽位上的数量（只读）。
         *
         * 这里包括「借用已全部归还、但载荷未能进入推迟表」的槽位：它既不在
         * `live_count`（身份已失效）也不在 `pending_released`（还没入表），只有
         * 这个计数能看见。关闭/重建存储前必须为 0，否则责任会被静默丢掉。
         */
        uint32 UnsettledReleaseCount() const noexcept
        {
            uint32 count = 0;

            for (int i = 0; i < SlotCount(); ++i)
            {
                const Slot &slot = At(i);
                if (!slot.alive && slot.release_pending)
                    ++count;
            }

            return count;
        }

        /**
         * 指定身份当前未归还的借用数（0 = 未被借用，也包含「身份无效/已失效」）。
         *
         * 用途：所有者要在**不改变任何状态**的前提下判定「这条载荷能否物理销毁」。
         * `ReleaseSlot` 只能事后告诉你 `DeferredUses`，而那时身份已经失效 —— 对
         * 「借用中就该整体拒绝销毁」的语义（例如 RenderTarget 的 Destroy）来说太晚。
         */
        uint32 BorrowCountOf(const Handle handle) const noexcept
        {
            if (!handle.IsValid())
                return 0;

            const Slot *slot = ResolveSlot(handle);
            return slot ? slot->borrow_count : 0;
        }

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

            const bool was_free = SlotCountsAsFree(*slot);
            const bool was_sealed = slot->sealed;
            const Payload *released_payload = slot->payload;
            UnindexPayload(released_payload);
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
                    IndexPayload(released_payload, handle.Index());
                    ++stats.live_count;
                    --stats.total_released;
                    return SlotReleaseResult::Failed;
                }

                slot->release_pending = true;
                UpdateDerivedStatsForSlot(was_free, was_sealed, *slot);
                ++stats.blocked_release_count;
                return SlotReleaseResult::DeferredUses;
            }

            out_payload      = slot->payload;
            slot->payload    = nullptr;

            if (!slot->sealed)
                PushFreeSlot(handle.Index());

            UpdateDerivedStatsForSlot(was_free, was_sealed, *slot);
            return SlotReleaseResult::Released;
        }

        /**
         * 物理销毁前的「必须失效」释放：**不分配内存**，不会因空闲表预留失败而留下
         * 「载荷已被调用方销毁、槽位却仍 Alive」的悬空责任。
         *
         * 与 `ReleaseSlot` 的区别只在失败语义：
         *   · 空闲表收不下本槽位时，不再回滚成 Alive，而是把槽位**封存**
         *     （`sealed`，永不复用）；代价是容量，换来「不悬空、不失败」；
         *   · 仍有借用时不做任何更改并返回 `DeferredUses` —— 调用方**不得**销毁载荷，
         *     必须等最后一份借用归还后再走常规释放；
         *   · 身份无效/槽位不存在返回 `Failed`，此时也没有载荷可交出。
         *
         * 调用方必须只在「载荷此刻真的可以销毁」时使用本函数；它不替代退休门与
         * 完成证据，只保证身份失效这一步不会失败。
         */
        SlotReleaseResult ReleaseSlotGuaranteed(const Handle handle, Payload *&out_payload) noexcept
        {
            out_payload = nullptr;

            // 不走 ResolveSlot：它要求域仍 Alive，而销毁路径可能已在域关闭之后。
            Slot *slot = FindSlotByIdentity(handle);
            if (!slot || !slot->alive)
            {
                ++stats.reject_count;
                return SlotReleaseResult::Failed;
            }

            if (slot->borrow_count != 0)
            {
                // 身份仍存活、载荷仍挂在槽位：调用方必须保留所有权。
                ++stats.blocked_release_count;
                return SlotReleaseResult::DeferredUses;
            }

            const bool was_free = SlotCountsAsFree(*slot);
            const bool was_sealed = slot->sealed;
            UnindexPayload(slot->payload);
            slot->alive = false;
            if (stats.live_count > 0)
                --stats.live_count;
            ++stats.total_released;

            out_payload   = slot->payload;
            slot->payload = nullptr;

            if (!slot->sealed)
            {
                if (!ReserveOneFreeSlot())
                {
                    // 不分配任何替代结构：封存槽位（容量代价）而不是留下悬空身份。
                    slot->sealed = true;
                    ++stats.reject_count;
                }
                else
                    PushFreeSlot(handle.Index());
            }

            UpdateDerivedStatsForSlot(was_free, was_sealed, *slot);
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
            snapshot.slot_count   = static_cast<uint32>(slot_index.GetCount());
            snapshot.free_count   = derived_free_count;
            snapshot.sealed_count = derived_sealed_count;
            return snapshot;
        }

        Handle FindHandle(const Payload *payload) const noexcept
        {
            if (!payload || domain == 0)
                return Handle();

            uint32 indexed = 0;
            if (payload_index.TryGetValueByKey(static_cast<const void *>(payload), indexed)
                && static_cast<int>(indexed) < SlotCount())
            {
                const Slot &slot = At(static_cast<int>(indexed));
                if (slot.alive && slot.payload == payload)
                    return Handle::Make(domain,
                        typename Handle::SlotRef{indexed, slot.generation});
            }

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
         * ⚠ 本函数会丢弃无借用槽位的载荷指针，之后 `TakeAllAlive` 恒为空。
         * **所有者销毁路径必须用 `InvalidateAllAndTakeAlive`**；本函数只用于
         * 「载荷由别处持有」的注册表（例如资产表按外部键回收）与诊断。
         *
         * 空闲表/推迟表预留失败只会让对应槽位无法复用（安全但占位），不会让
         * 身份继续可解析，也不会丢载荷。
         */
        void InvalidateAll() noexcept
        {
            for (int i = 0; i < SlotCount(); ++i)
            {
                Slot &slot = At(i);

                // 在途预留同样必须作废：否则控制块里会一直留着调用方的载荷指针，
                // 而调用方早已按「准备失败/取消」把它销毁了。
                if (slot.reserved)
                {
                    CancelReservedSlot(slot, static_cast<uint32>(i));
                    continue;
                }

                if (!slot.alive)
                    continue;

                const bool was_free = SlotCountsAsFree(slot);
                const bool was_sealed = slot.sealed;

                UnindexPayload(slot.payload);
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
                    UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
                    continue;
                }

                slot.payload = nullptr;

                if (!slot.sealed)
                    PushFreeSlot(static_cast<uint32>(i));

                UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
            }
        }

        /**
         * 让**全部**句柄立即失效，并把**无借用**的载荷移交给调用方。
         *
         * 与 `InvalidateAll` 的唯一区别：无借用槽位的 `payload` 不是被丢掉，而是
         * 追加进 `out_alive`，由唯一所有者决定物理销毁顺序。
         *
         * 为什么必须成对提供：`InvalidateAll` 之后 `TakeAllAlive` **恒为空** ——
         * 载荷指针已在失效时清掉，所有者再也拿不到它。任何「先关闭域、再取存活
         * 载荷销毁」的写法都会把全部载荷漏掉；这不是理论风险，`RenderPassManager`
         * 与字体缓存都曾这样写（rh-close-handout）。
         *
         * 有借用的槽位仍走 `release_pending`：身份立即失效，载荷**不**在此移交，
         * 而是在最后一次借用归还时进入 `pending_released`（`TakePendingReleased`）。
         * 因此本函数不会提前销毁借用中的对象。
         *
         * 移交失败（容量追加失败）时槽位保持原样：身份已失效、载荷仍挂在槽位上，
         * 宁可让所有者按残留清单处置，也不丢指针。
         *
         * @return 本次移交的载荷数量（不含借用中推迟的部分）
         */
        uint32 InvalidateAllAndTakeAlive(ValueArray<Payload *> &out_alive) noexcept
        {
            uint32 taken = 0;

            for (int i = 0; i < SlotCount(); ++i)
            {
                Slot &slot = At(i);

                // 在途预留同样必须作废：否则控制块里会一直留着调用方的载荷指针，
                // 而调用方早已按「准备失败/取消」把它销毁了。
                if (slot.reserved)
                {
                    CancelReservedSlot(slot, static_cast<uint32>(i));
                    continue;
                }

                if (!slot.alive)
                    continue;

                const bool was_free = SlotCountsAsFree(slot);
                const bool was_sealed = slot.sealed;

                UnindexPayload(slot.payload);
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
                    UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
                    continue;
                }

                if (slot.payload)
                {
                    try
                    {
                        out_alive.Add(slot.payload);
                    }
                    catch (...)
                    {
                        // 追加失败：保留载荷与槽位（身份已失效），不丢指针。
                        ++stats.reject_count;
                        UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
                        continue;
                    }

                    ++taken;
                }

                slot.payload = nullptr;

                if (!slot.sealed)
                    PushFreeSlot(static_cast<uint32>(i));

                UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
            }

            return taken;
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

            // 一次域查找同时校验域 Alive 与完整设备代际（原实现分两次线性扫描）。
            if (!domain_authority
                || !domain_authority->IsAliveWithDeviceGeneration(domain, expected_device_generation))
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

        /// 凭据 → 预留槽。代际/标志任一不符即视为凭据失效（重复提交/取消）。
        Slot *FindReservedSlot(const RegistrationReservation &reservation) noexcept
        {
            if (!reservation.valid || domain == 0)
                return nullptr;

            if (static_cast<int>(reservation.index) >= SlotCount())
                return nullptr;

            Slot *slot = &At(static_cast<int>(reservation.index));

            if (!slot->reserved || slot->alive || slot->generation != reservation.generation)
                return nullptr;

            return slot;
        }

        /// 预留槽就地作废：清载荷、归还空闲位。不分配（容量已在预留时备妥）。
        void CancelReservedSlot(Slot &slot, const uint32 index) noexcept
        {
            const bool was_free = SlotCountsAsFree(slot);
            const bool was_sealed = slot.sealed;

            slot.reserved        = false;
            slot.payload         = nullptr;
            slot.borrow_count    = 0;
            slot.release_pending = false;

            if (stats.reserved_count > 0)
                --stats.reserved_count;

            ++stats.registration_cancelled;

            UpdateDerivedStatsForSlot(was_free, was_sealed, slot);

            if (!slot.sealed)
                PushFreeSlot(index);
        }

        /// 最后一次借用归还：把载荷移入推迟释放表，并回收槽位。
        /// @return false = 载荷未能入表，`release_pending` 与载荷原样保留
        bool CompletePendingRelease(Slot &slot, const uint32 index) noexcept
        {
            if (inject_pending_commit_failure)
            {
                // 已预留容量却仍入表失败：槽位必须原样保留，等重试入口结算。
                ++stats.reject_count;
                return false;
            }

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
                    return false;
                }
            }

            const bool was_free = SlotCountsAsFree(slot);
            const bool was_sealed = slot.sealed;

            slot.payload         = nullptr;
            slot.release_pending = false;

            if (!slot.sealed)
                PushFreeSlot(index);

            UpdateDerivedStatsForSlot(was_free, was_sealed, slot);
            ++stats.deferred_released;
            return true;
        }
    };
}//namespace hgl
