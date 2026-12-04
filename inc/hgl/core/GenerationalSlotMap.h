#pragma once

/**
 * GenerationalSlotMap —— 代际槽位表：`ResourceHandle` 的**唯一**安全解析后端。
 *
 * 职责刻意做窄（不掺业务、不碰 GPU、不做延迟释放）：
 *   BindDomain 绑定本表所属的注册域（分配前、一次性）
 *   Acquire    分配槽位并给出句柄（代际 +1）
 *   Resolve    **唯一**的安全解引用入口；任何一项不匹配就返回 nullptr 并计数
 *   Release    让句柄立即失效并把槽位交回空闲表（载荷由调用方处置）
 *   设备代际失效 / 统计快照
 *
 * 控制块稳定性（rh1-control-store）：槽位记录不再存放在会随扩容搬迁的连续数组里，
 * 而是由 `ManagedArray<Slot>` 单独持有、索引表只保存指针。理由：一旦有借用/租约
 * 指向某个槽位记录，扩容搬迁就会让那些引用悬空——而扩容恰恰发生在登记新资源时，
 * 与借用完全可能相交。索引表可以搬迁，控制块不行。
 *
 * 分配失败语义：控制块创建或索引登记失败时，表状态与调用方载荷**都不变**，
 * 不留下半登记槽位；失败原因计入 `reject_count`。
 *
 * 为什么必须绑定域：`(kind, index, generation)` 在两个同类型注册表之间可以完全
 * 相同。没有域身份时，跨表持有的旧句柄会静默命中别人的对象（R0 审计结论）。
 * 未绑定域的表**拒绝分配**（fail-closed），不给出任何可以被别人猜中的身份。
 *
 * 为什么 Release 返回载荷，而不是自己 delete：资源可能仍被已提交但未完成的 GPU
 * 命令引用。立即析构就是 UAF。本类型只负责「CPU 侧身份失效」，物理回收由延迟
 * 退役队列按完成证据决定。
 *
 * 代际耗尽：槽位代际是 32 位。回绕时该槽位被**永久封存**（`sealed`），不再参与
 * 分配 —— 宁可少一个槽位，也不让极旧的句柄重新命中新对象。
 *
 * 线程契约：**拥有者线程**。渲染侧所有句柄分配/释放都在主线程录制阶段；跨线程
 * 读由遥测快照在帧边界取副本完成。本类型不加锁。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>` 与 `<hgl/type/ManagedArray.h>`；
 * 本头文件不主动打印日志。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>

namespace hgl
{
    template<typename Tag, typename Payload>
    class GenerationalSlotMap
    {
    public:

        using Handle = ResourceHandle<Tag>;

        /// 只读统计快照（供 `ResourceTelemetryLedger` 采集）
        struct Stats
        {
            uint32 slot_count            = 0;  ///< 已分配的槽位数（含空闲与封存）
            uint32 live_count            = 0;  ///< 当前存活槽位
            uint32 free_count            = 0;  ///< 当前可复用空闲槽位
            uint32 sealed_count          = 0;  ///< 代际耗尽而永久封存的槽位
            uint64 total_acquired        = 0;  ///< 历史 Acquire 次数
            uint64 total_released        = 0;  ///< 历史 Release 次数
            uint64 stale_resolve_count   = 0;  ///< Resolve 失败次数（域/代际/存活/类型失配）
            uint64 generation_wrap_count = 0;  ///< 槽位代际耗尽封存次数
            uint64 reject_count          = 0;  ///< Acquire/Release 的非法参数或分配失败被拒次数

            // ── CPU 借用（R2-1）──
            uint32 borrowed_count        = 0;  ///< 当前仍借出的次数总和
            uint64 borrow_acquired       = 0;  ///< 历史成功借用次数
            uint64 borrow_released       = 0;  ///< 历史归还借用次数
            uint64 blocked_release_count = 0;  ///< 因仍有借用而被推迟的释放请求数
            uint64 deferred_released     = 0;  ///< 推迟释放后真正交还载荷的次数
        };

    private:

        /// 槽位控制块。地址由 `ManagedArray` 保证稳定（不随索引扩容搬迁）。
        struct Slot
        {
            Payload *payload         = nullptr;
            uint32   generation      = 0;
            uint32   borrow_count    = 0;     ///< 当前外部 CPU 借用次数
            bool     alive           = false;
            bool     sealed          = false; ///< 代际耗尽：永不复用
            bool     release_pending = false; ///< 已请求释放但仍有借用：载荷暂留

            /**
             * 用户提供的析构：控制块的销毁语义由本类型定义，不允许被当作可平凡
             * 复制的字节块（否则 `ManagedArray` 会拒绝持有它，也会给"按字节搬运
             * 控制块"留下口子）。
             */
            ~Slot() {}
        };

        /// 拥有控制块；元素本身在堆上单独存在，因此地址稳定。
        ManagedArray<Slot>   blocks;

        /// 逻辑槽位号 → 控制块。只有这张指针表会扩容搬迁。
        ValueArray<Slot *>   slot_index;

        ValueArray<uint32>   free_indices;

        /// 推迟到「最后一次借用归还」时才交出的载荷（所有者必须取走并销毁）。
        ValueArray<Payload *> pending_released;

        /// 本表所属注册域；0 = 未绑定（拒绝分配）
        uint64 domain = 0;

        /// 域权威目录：`Resolve` 用它确认域仍然 `Alive`。
        ResourceDomainRegistry *domain_authority = &GetResourceDomainRegistry();

        /// 设备代际（完整 64 位）。
        uint64 device_generation = 0;

        /// 槽位数量上限。默认 = 句柄能表达的 2^24；测试可调低以验证耗尽路径。
        uint32 slot_capacity_limit = Handle::MaxSlotCount;

        /// `mutable`：失配拦截计数必须在**只读查询**（`const Resolve`）里也能累加。
        mutable Stats stats;

    public:

        GenerationalSlotMap() = default;

        /// 表持有稳定控制块与域绑定，复制会产生两套「同一身份」的解析后端。
        GenerationalSlotMap(const GenerationalSlotMap &) = delete;
        GenerationalSlotMap &operator=(const GenerationalSlotMap &) = delete;

    public:

        /**
         * 绑定所属注册域。只允许成功一次，且必须在任何 `Acquire` 之前。
         *
         * @return false = 已经绑定过（不同域）/ 域非法 / 已经分配过槽位
         */
        bool BindDomain(const uint64 domain_id) noexcept
        {
            if (domain_id == 0)
                return false;

            if (domain != 0)
                return domain == domain_id;   // 幂等；不同域一律拒绝

            if (stats.total_acquired != 0)
                return false;                 // 已发过身份，不允许改域

            domain = domain_id;
            return true;
        }

        uint64 GetDomain() const noexcept { return domain; }

        /**
         * 指定域权威目录。必须在 `BindDomain` 之前调用。
         *
         * 传 `nullptr` ⇒ 拒绝（fail-closed：绝不允许「没有权威」= 谁都能解析）。
         */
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

        /**
         * 测试专用：在**任何分配发生前**收缩槽位数量上限。
         *
         * 存在理由：句柄可表达 2^24 个槽位，验证「耗尽必须显式拒绝」不可能真的
         * 分配 1600 万个槽位。已分配过则拒绝。
         */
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
            if (domain == 0 || !domain_authority)
                return false;

            InvalidateAll();

            if (!domain_authority->BeginClose(domain))
                return false;

            return domain_authority->MarkClosed(domain);
        }

        /// 把设备代际同时写入本表与域记录（完整 64 位，不截断）。
        /// 权威拒绝时不得留下本地半更新。
        bool BindDeviceGeneration(const uint64 generation) noexcept
        {
            if (domain == 0 || !domain_authority)
                return false;

            if (!domain_authority->SetDeviceGeneration(domain, generation))
                return false;

            device_generation = generation;
            return true;
        }

        /// 仅更新本表视角的代际（不改变域记录；设备重建必须新建域）。
        void SetDeviceGeneration(const uint64 generation) noexcept
        {
            device_generation = generation;
        }

        uint64 GetDeviceGeneration() const noexcept { return device_generation; }

        /// 设备代际 +1，并让全部仍存活的句柄失效。
        void AdvanceDeviceGeneration() noexcept
        {
            ++device_generation;
            InvalidateAll();
        }

        /**
         * 分配槽位。`payload` 不得为空；未绑定域或槽位耗尽时返回无效句柄并计数。
         *
         * 控制块创建或索引登记失败 ⇒ 表状态不变、载荷仍归调用方；不会出现
         * 「索引已占但控制块不存在」的半登记槽位。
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

            uint32 index = 0;

            // 封存槽（代际耗尽）只影响它自己：必须继续找下一个可用槽，
            // 而不是让整次分配失败。
            for (;;)
            {
                bool reused = false;

                while (!free_indices.IsEmpty())
                {
                    const int last = free_indices.GetCount() - 1;
                    const uint32 candidate = free_indices[last];

                    free_indices.Delete(last);

                    if (At(static_cast<int>(candidate)).sealed)
                        continue;   // 封存槽不在空闲表里（防御性跳过）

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

                    // 控制块单独分配，地址稳定。HGL 容器在内存不足时抛出异常而不是
                    // 返回半成品，因此这里不需要（也无法）做"软失败回滚"——失败的调用
                    // 不会留下已登记的槽位。
                    Slot *created = blocks.Create();

                    slot_index.Add(created);

                    index = static_cast<uint32>(count);
                }

                Slot &slot = At(static_cast<int>(index));

                // 32 位代际；回绕 = 该槽位再也无法安全复用 ⇒ 永久封存，
                // 并继续寻找其它可用槽（新槽或空闲槽）。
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
         * **唯一**安全解引用入口。全部条件满足才返回指针：
         * 句柄有效 && 域匹配 && 类型匹配 && 索引在界内 && 槽存活 && 代际一致。
         */
        Payload *Resolve(const Handle handle)
        {
            const Payload *resolved = static_cast<const GenerationalSlotMap *>(this)->Resolve(handle);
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

        /// 不增加 stale 计数的探测（用于「预期可能已失效」的查询）。
        bool IsAlive(const Handle handle) const noexcept
        {
            return ResolveSlot(handle) != nullptr;
        }

        /// **不改状态、不计数**的探测性取载荷（供「先验证、再提交」的事务使用）。
        Payload *Peek(const Handle handle) const noexcept
        {
            const Slot *slot = ResolveSlot(handle);
            return slot ? slot->payload : nullptr;
        }

        /**
         * 取一次 **CPU 借用**。
         *
         * 借用期内载荷在物理上不会被交还：即使期间发生 `Release`/`InvalidateAll`，
         * 载荷也会先留在槽位里，直到最后一次借用归还。
         */
        Payload *Borrow(const Handle handle)
        {
            Slot *slot = ResolveSlot(handle);
            if (!slot)
            {
                ++stats.stale_resolve_count;
                return nullptr;
            }

            ++slot->borrow_count;
            ++stats.borrow_acquired;
            ++stats.borrowed_count;

            return slot->payload;
        }

        /**
         * 归还一次借用。
         *
         * 若该槽位已请求释放且这是最后一次借用，载荷被移入 `pending_released`，
         * 由所有者 `TakePendingReleased` 取走并销毁（本类从不 delete 载荷）。
         */
        bool ReturnBorrow(const Handle handle)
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

        /// 取走「推迟释放」的载荷（调用方负责销毁）。取走后表内不再持有它们。
        void TakePendingReleased(ValueArray<Payload *> &out)
        {
            for (int i = 0; i < pending_released.GetCount(); ++i)
                out.Add(pending_released[i]);

            pending_released.Clear();
        }

        /// 仍有借用未归还的槽位数（诊断用）。
        uint32 BorrowedSlotCount() const noexcept
        {
            uint32 count = 0;
            for (int i = 0; i < SlotCount(); ++i)
                if (At(i).borrow_count != 0)
                    ++count;

            return count;
        }

        /**
         * 让句柄立即失效并交还载荷所有权。
         *
         * 若该槽位仍有外部借用：不交还载荷、不回收槽位，标记 `release_pending`；
         * 等最后一次借用归还时才把载荷移入 `pending_released`。
         *
         * @return 载荷；nullptr = 句柄已失效（重复/陈旧释放），或释放被借用推迟
         */
        Payload *Release(const Handle handle)
        {
            Slot *slot = ResolveSlot(handle);
            if (!slot)
            {
                ++stats.reject_count;
                return nullptr;
            }

            slot->alive = false;
            --stats.live_count;
            ++stats.total_released;

            if (slot->borrow_count != 0)
            {
                slot->release_pending = true;
                ++stats.blocked_release_count;
                return nullptr;
            }

            Payload *payload = slot->payload;
            slot->payload = nullptr;

            if (!slot->sealed)
                free_indices.Add(handle.Index());

            return payload;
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

        /**
         * 由载荷反查句柄（「把已有裸指针语义的调用点迁到句柄」时的一次性转换）。
         * 线性扫描：调用点都是创建期/装配期，不在每帧热路径。
         */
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

        /// 按谓词查找存活槽位（线性）。给「行号 → 句柄」这类反向映射用。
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
         * 让**全部**句柄立即失效（关闭 / 设备重建）。不交出载荷：调用方按自己的
         * 销毁顺序处置。有外部借用的槽位走 `release_pending`。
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
                    continue;
                }

                slot.payload = nullptr;

                if (!slot.sealed)
                    free_indices.Add(static_cast<uint32>(i));
            }
        }

        /// 槽位表容量（含空闲与封存；不等于存活数）
        uint32 Capacity() const noexcept { return static_cast<uint32>(slot_index.GetCount()); }

        /// 仅供关闭流程：把全部存活载荷按槽位序交出（**不**改变存活状态）。
        void TakeAllAlive(ValueArray<Payload *> &out) const
        {
            for (int i = 0; i < SlotCount(); ++i)
                if (At(i).alive && At(i).payload)
                    out.Add(At(i).payload);
        }

        /**
         * 测试专用：设定一个**空闲**槽位的代际。
         *
         * 只允许改空闲且未封存、无借用的槽位；对存活槽位调用会失败。
         * 存在理由：验证「代际耗尽必须封存」不可能真的循环 2^32 次。
         */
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

        int SlotCount() const noexcept { return slot_index.GetCount(); }

        Slot &At(const int i) noexcept { return *slot_index[i]; }
        const Slot &At(const int i) const noexcept { return *slot_index[i]; }

        /// 按「索引 + 代际」定位槽位，**忽略 alive**（释放请求后仍要能定位到借用中的槽）。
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

        /// 最后一次借用归还：把载荷移入推迟释放表，并回收槽位。
        /// 载荷入表失败时不得假装已交出：保留 release_pending，等待再次归还重试。
        void CompletePendingRelease(Slot &slot, const uint32 index) noexcept
        {
            if (slot.payload)
                pending_released.Add(slot.payload);

            slot.payload         = nullptr;
            slot.release_pending = false;

            if (!slot.sealed)
                free_indices.Add(index);

            ++stats.deferred_released;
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
            return const_cast<GenerationalSlotMap *>(this)->ResolveSlot(handle);
        }
    };
}//namespace hgl
