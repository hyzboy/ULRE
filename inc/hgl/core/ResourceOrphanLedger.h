#pragma once

/**
 * 资源份额「未履行归还责任」的持久承接者。
 *
 * 为什么需要独立于注册表/退休簿：注册表析构后仍可能有份额在别的线程析构，
 * 退休簿也可能带着未完成的记录先消亡。若责任只写在即将销毁的对象里，计数会
 * 随对象一起蒸发 —— 「封口测试通过、真实析构却丢责」正是这个缺口。
 *
 * 本台账只记录**责任身份**：
 *   · 不拥有载荷、不销毁载荷、不是第二套退休权威；
 *   · 不证明资源已退休，只证明「这里还有一份没人履行的归还责任」；
 *   · 有界（`kMaxRecords`），溢出按 owner 归因，无法归因的部分单列为
 *     `unattributed` —— 绝不再把不同 owner 的溢出合并到「最后一个」名下。
 *
 * 消费入口分两类：
 *   · `DrainFor(owner_id)`：某个注册表实例的显式回收；
 *   · `DrainAllRegisteredOrphanLedgers()`：宿主收尾时遍历所有 Tag 的台账，
 *     逐条记录后清空。二者都不会把「记录了」当成「资源已退休」。
 *
 * 责任容量使用**按凭据归属**的预留：发行方取得 `OrphanReservation`，只有该
 * 凭据能被对应责任消费/归还，台账不会因为别人重复记录或失败而吞掉名额。
 *
 * 线程安全：内部互斥；任意线程可 `Record`，消费由收尾方显式调用。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/type/ValueArray.h>
#include <hgl/sync/Atomic.h>
#include <hgl/sync/Mutex.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

namespace hgl
{
    /**
     * 注册表实例的进程单调身份：台账按它归因与消费。
     *
     * 不能退化成「按 Tag 全局一份」：同一进程可能有多个同 Tag 的注册表，
     * 任一方消费全局台账都会把别处尚未履行的责任吞掉。
     */
    inline uint64 NextHolderOwnerID() noexcept
    {
        static atom_uint64 next{1};
        return next.fetch_add(1);
    }

    /// 宿主收尾时调用的台账泵动函数。
    /// 返回 true 表示本次查询完整；false = 无法判定（不得当成「没有责任」）。
    using OrphanLedgerDrainFn = bool (*)(void *user, uint32 &residue);

    /**
     * 所有 `ResourceHolderOrphanLedger<Tag>` 的进程级索引。
     *
     * 注册在台账首次创建时完成，因此「谁在用哪些 Tag」不需要集中列举；宿主
     * 收尾时一次遍历即可，避免某个 Tag 的责任只因没人记得调用 `Drain()` 而
     * 永远留在台账里。
     */
    class OrphanLedgerDrainRegistry
    {
        struct Entry
        {
            OrphanLedgerDrainFn fn   = nullptr;
            void               *user = nullptr;
        };

        mutable hgl::Mutex lock;
        ValueArray<Entry>  entries;
        /// 有台账未能登记（扩容失败）⇒ 遍历结果不完整，调用方不得判定干净。
        bool               registration_incomplete = false;

    public:

        static OrphanLedgerDrainRegistry &Instance() noexcept
        {
            // 进程生命周期：台账可能在进程收尾阶段才记录，不能参与静态析构顺序。
            static OrphanLedgerDrainRegistry *registry = new OrphanLedgerDrainRegistry();
            return *registry;
        }

        void Register(OrphanLedgerDrainFn fn, void *user) noexcept
        {
            if (!fn)
                return;

            hgl::MutexLock guard(&lock);

            try
            {
                for (int i = 0; i < entries.GetCount(); ++i)
                    if (entries[i].fn == fn && entries[i].user == user)
                        return;

                Entry entry;
                entry.fn   = fn;
                entry.user = user;
                entries.Add(entry);
            }
            catch (...)
            {
                // 注册失败会让「遍历所有 Tag」漏掉整本台账：这必须作为不可判定
                // 事实传出去，而不是静默少查一个 Tag 后报告干净。
                registration_incomplete = true;
            }
        }

        /// 遍历所有已注册台账并逐条**报告**未履行的责任（不消费）。
        /// @return false = 结果不可判定（注册不完整或快照失败），此时 out 无意义。
        bool PendingAll(uint32 &out) noexcept
        {
            out = 0;

            ValueArray<Entry> snapshot;

            {
                hgl::MutexLock guard(&lock);

                if (registration_incomplete)
                    return false;

                try
                {
                    snapshot = entries;
                }
                catch (...)
                {
                    return false;   // 复制失败不可判定，不得上报 0
                }
            }

            for (int i = 0; i < snapshot.GetCount(); ++i)
            {
                if (!snapshot[i].fn)
                    continue;

                uint32 residue = 0;

                if (!snapshot[i].fn(snapshot[i].user, residue))
                    return false;

                out += residue;
            }

            return true;
        }
    };

    /**
     * 责任容量预留的凭据（0 = 无效）。
     *
     * 预留必须**按责任归属**消费/归还：全局计数无法判断某次 `Record` 用的是
     * 谁的容量，一条记录的重复/失败就会吞掉另一条尚未落账责任的名额。凭据
     * 由发行方持有，`Record` 只消费显式传入的那一份。
     */
    using OrphanReservation = uint64;

    /**
     * 越界析构责任的**持久承接者**（按资源 Tag 分域）。
     */
    template<typename Tag>
    class ResourceHolderOrphanLedger
    {
    public:

        using Handle = ResourceHandle<Tag>;

        /// 台账上限：责任可能永远无法退休，不能让记录无界增长。
        static constexpr int kMaxRecords     = 4096;
        /// 可归因的溢出 owner 上限；超出部分进入 `unattributed`（不归给任何人）。
        static constexpr int kMaxOwnerBuckets = 32;

        struct OrphanRecord
        {
            Handle handle;
            uint64 owner_id = 0;
            uint64 serial   = 0;
            uint32 index    = 0;
        };

        static ResourceHolderOrphanLedger &Instance() noexcept
        {
            // 进程生命周期：cookie 可能在进程收尾阶段才析构，因此故意不让它
            // 参与函数内静态对象的析构顺序（静态析构晚于 cookie 会 UAF）。
            static ResourceHolderOrphanLedger *ledger = CreateAndRegister();
            return *ledger;
        }

        /**
         * 写入一条未履行责任。
         *
         * `reservation` 是该责任随身份转入的容量凭据：只有它自己能被消费/归还，
         * 不会影响其他 owner 或其他身份尚未落账的名额。重复记录（同一
         * owner+handle+serial）仍会消费凭据——那份义务已经由既有记录代表，
         * 留着凭据只会让台账容量永久虚占。
         */
        void Record(const uint64 owner_id, const Handle handle,
                    const uint64 serial, const uint32 index,
                    const OrphanReservation reservation = 0) noexcept
        {
            hgl::MutexLock guard(&lock);

            // 先按凭据精确消费：无论后面的去重/溢出结果如何，这份容量都属于
            // 当前这条责任，不能留在账上被另一条责任冒领。
            const bool backed = ConsumeReservationLocked(reservation);

            // 同一责任可能从两条路径到达（封口扫描与封口后晚到的份额归还各
            // 记一次）。它们描述的是同一份义务，不是两份：按 owner+handle+serial
            // 去重，避免把「恰好一次」放大成「两次未履行」。
            for (int i = 0; i < records.GetCount(); ++i)
            {
                if (records[i].owner_id == owner_id &&
                    records[i].serial == serial &&
                    records[i].handle == handle)
                    return;
            }

            // 无凭据责任不得挤占仍然保留给别的责任的容量：后者若溢出，
            // 身份明细会丢失，只剩一个计数。只有「记录 + 未消费预留」
            // 都放得下时才接受无凭据记录。
            if (!backed &&
                records.GetCount() + reservations.GetCount() >= kMaxRecords)
            {
                NoteOverflow(owner_id);
                return;
            }

            if (records.GetCount() >= kMaxRecords)
            {
                NoteOverflow(owner_id);
                return;
            }

            try
            {
                OrphanRecord item;
                item.owner_id = owner_id;
                item.handle   = handle;
                item.serial   = serial;
                item.index    = index;
                records.Add(item);
            }
            catch (...)
            {
                NoteOverflow(owner_id);
            }
        }

        /**
         * 为一条**将来可能产生**的责任预留台账容量。
         *
         * 发行份额 / 建立待交接身份之前调用；返回 0 表示台账已满或分配失败，
         * 调用方必须拒绝发行，而不是先发行再赌「以后还能记下来」。
         * 预留只是容量保证，不产生记录；`Record` 写入时消费对应凭据，身份若
         * 最终无需记录则由 `ReleaseReservation()` 归还。
         */
        OrphanReservation ReserveResponsibility() noexcept
        {
            hgl::MutexLock guard(&lock);

            if (records.GetCount() + reservations.GetCount() >= kMaxRecords)
                return 0;

            try
            {
                reservations.Reserve(reservations.GetCount() + 1);
                records.Reserve(static_cast<int>(records.GetCount() + reservations.GetCount()) + 1);
            }
            catch (...)
            {
                return 0;
            }

            const OrphanReservation token = ++next_reservation_token;

            if (token == 0)
                return 0;   // 发号耗尽：拒绝发行，绝不复用旧凭据

            try
            {
                if (reservations.Add(token) < 0)
                    return 0;
            }
            catch (...)
            {
                return 0;
            }

            return token;
        }

        /// 归还一份没有用掉的预留（身份最终没有留下责任）。未知凭据不消费他人名额。
        void ReleaseReservation(const OrphanReservation reservation) noexcept
        {
            if (reservation == 0)
                return;

            hgl::MutexLock guard(&lock);
            ConsumeReservationLocked(reservation);
        }

        /// 当前预留但尚未落账的责任条数（诊断）。
        uint32 ReservedCount() const noexcept
        {
            hgl::MutexLock guard(&lock);
            return static_cast<uint32>(reservations.GetCount());
        }

        /// 尚未被消费的孤儿责任数（含溢出的上界）。
        uint32 PendingCount() const noexcept
        {
            hgl::MutexLock guard(&lock);

            uint32 count = static_cast<uint32>(records.GetCount()) + overflow_unattributed;

            for (int i = 0; i < overflow_owner_count; ++i)
                count += overflow_owners[i].count;

            return count;
        }

        /// 某个注册表实例尚未被消费的责任数（无法归因的溢出不计入任何 owner）。
        uint32 PendingCountFor(const uint64 owner_id) const noexcept
        {
            hgl::MutexLock guard(&lock);

            uint32 count = 0;

            for (int i = 0; i < records.GetCount(); ++i)
                if (records[i].owner_id == owner_id)
                    ++count;

            const int bucket = FindOverflowBucket(owner_id);

            if (bucket >= 0)
                count += overflow_owners[bucket].count;

            return count;
        }

        /// 无法归因到具体 owner 的溢出条数（必须让报告保持非零，不得被 Clean 掩盖）。
        uint32 UnattributedCount() const noexcept
        {
            hgl::MutexLock guard(&lock);
            return overflow_unattributed;
        }

        /**
         * 测试注入：让下一次快照/报告路径走「无法查询」分支。
         *
         * 用来证明「查询失败」不会退化成「责任为零」。生产不得开启。
         */
        void SetSnapshotFailureForTesting(const bool on) noexcept
        {
            hgl::MutexLock guard(&lock);
            inject_snapshot_failure = on;
        }

        bool HasOverflow() const noexcept
        {
            hgl::MutexLock guard(&lock);

            if (overflow_unattributed != 0)
                return true;

            for (int i = 0; i < overflow_owner_count; ++i)
                if (overflow_owners[i].count != 0)
                    return true;

            return false;
        }

        /// 枚举仍有未消费责任的 owner（不消费，供诊断与逐 owner 泵动）。
        void PendingOwners(ValueArray<uint64> *out) const noexcept
        {
            if (!out)
                return;

            hgl::MutexLock guard(&lock);

            try
            {
                for (int i = 0; i < records.GetCount(); ++i)
                {
                    bool seen = false;

                    for (int j = 0; j < out->GetCount(); ++j)
                        if ((*out)[j] == records[i].owner_id)
                        {
                            seen = true;
                            break;
                        }

                    if (!seen)
                        out->Add(records[i].owner_id);
                }

                for (int i = 0; i < overflow_owner_count; ++i)
                {
                    bool seen = false;

                    for (int j = 0; j < out->GetCount(); ++j)
                        if ((*out)[j] == overflow_owners[i].owner_id)
                        {
                            seen = true;
                            break;
                        }

                    if (!seen)
                        out->Add(overflow_owners[i].owner_id);
                }
            }
            catch (...)
            {
                // 枚举失败只让诊断不完整；责任本身仍保留。
            }
        }

        /// 进程收尾显式泵动：消费全部孤儿责任并返回条数（含无法归因的溢出）。
        /// 进程收尾后预留已无意义，一并清空，让 `Drain` 成为真正的收支归零。
        uint32 Drain() noexcept
        {
            hgl::MutexLock guard(&lock);

            const uint32 count = PendingCountLocked();

            records.Clear();
            reservations.Clear();
            overflow_owner_count  = 0;
            overflow_unattributed = 0;

            return count;
        }

        /**
         * 按注册表实例显式泵动：只消费该 owner 的记录并返回条数。
         *
         * 无法归因的溢出**不**被任何 owner 消费 —— 它是全局未知残留，只能由
         * `Drain()`。分配失败保留台账并返回 0。
         */
        uint32 DrainFor(const uint64 owner_id, ValueArray<OrphanRecord> *out = nullptr) noexcept
        {
            hgl::MutexLock guard(&lock);

            // 事务化：先把要交付的记录复制出来并写给出参，任何一步可能失败时
            // 台账**一字未改**。此前的顺序先删溢出桶、再整体替换台账，最后才
            // 写 out —— 出参分配失败会返回 0，却在内部把责任删掉了。
            ValueArray<OrphanRecord> taken;

            try
            {
                taken.Reserve(static_cast<int>(records.GetCount()));

                for (int i = 0; i < records.GetCount(); ++i)
                    if (records[i].owner_id == owner_id)
                        taken.Add(records[i]);

                if (out)
                    *out = taken;
            }
            catch (...)
            {
                // 分配失败不消费任何责任；台账原样保留，下一轮可重试。
                return 0;
            }

            const int bucket = FindOverflowBucket(owner_id);
            uint32 overflow_taken = 0;

            if (bucket >= 0)
                overflow_taken = overflow_owners[bucket].count;

            // 以下只做原地删除/移位，不再分配，因此不会在「已交付」之后失败。
            for (int i = records.GetCount() - 1; i >= 0; --i)
                if (records[i].owner_id == owner_id)
                    records.Delete(i, 1);

            if (bucket >= 0)
                RemoveOverflowBucket(bucket);

            return static_cast<uint32>(taken.GetCount()) + overflow_taken;
        }

        /**
         * 只读快照：枚举某 owner 尚未履行的责任，**不消费**。
         *
         * 关闭对账用这个入口：日志/快照不是退休证据，记录必须留在台账里，
         * 直到责任真的被管理侧履行。
         *
         * @return false = 无法完整枚举（分配失败）；调用方按不可判定处理。
         */
        bool SnapshotFor(const uint64 owner_id, ValueArray<OrphanRecord> *out = nullptr,
                         uint32 *count_out = nullptr) const noexcept
        {
            hgl::MutexLock guard(&lock);

            if (inject_snapshot_failure)
                return false;

            uint32 count = 0;

            try
            {
                if (out)
                {
                    out->Reserve(static_cast<int>(records.GetCount()));

                    for (int i = 0; i < records.GetCount(); ++i)
                        if (records[i].owner_id == owner_id)
                            out->Add(records[i]);
                }

                for (int i = 0; i < records.GetCount(); ++i)
                    if (records[i].owner_id == owner_id)
                        ++count;

                const int bucket = FindOverflowBucket(owner_id);

                if (bucket >= 0)
                    count += overflow_owners[bucket].count;
            }
            catch (...)
            {
                // 枚举失败不可判定：不得把「查不到」返回成 0。
                return false;
            }

            if (count_out)
                *count_out = count;

            return true;
        }

        /// 宿主收尾：**只报告**未履行的责任，不消费（台账不是退休）。
        /// @return false = 无法完整查询（快照复制失败），不得当成「没有责任」。
        bool PendingAndReport(uint32 &out) const noexcept
        {
            out = 0;

            ValueArray<OrphanRecord> snapshot;
            uint32 overflow_total = 0;
            uint32 total = 0;

            {
                hgl::MutexLock guard(&lock);

                if (records.GetCount() == 0 && PendingCountLocked() == 0)
                    return true;

                if (inject_snapshot_failure)
                    return false;

                try
                {
                    snapshot = records;
                }
                catch (...)
                {
                    return false;   // 复制失败不可判定
                }

                overflow_total = PendingCountLocked() - static_cast<uint32>(snapshot.GetCount());
            }

            total = static_cast<uint32>(snapshot.GetCount()) + overflow_total;
            out = total;

            if (overflow_total != 0)
                MLogError(ECSCore, u8"[CLOSE] 孤儿份额台账溢出 %u 条（无身份明细）："
                          u8"它们同样未被履行，必须按未收敛处理", overflow_total);

            for (int i = 0; i < snapshot.GetCount(); ++i)
                MLogWarning(ECSCore, u8"[CLOSE] 未履行的份额归还责任（注册表已消亡，无法再退休）："
                            u8"owner=%llu handle=%llu/%llu serial=%llu index=%u",
                            static_cast<unsigned long long>(snapshot[i].owner_id),
                            static_cast<unsigned long long>(snapshot[i].handle.LowWord()),
                            static_cast<unsigned long long>(snapshot[i].handle.HighWord()),
                            static_cast<unsigned long long>(snapshot[i].serial),
                            snapshot[i].index);

            return true;
        }

        /// 已登记但尚未履行的责任总数（只读，不消费）。

    private:

        struct OwnerOverflow
        {
            uint64 owner_id = 0;
            uint32 count    = 0;
        };

        static ResourceHolderOrphanLedger *CreateAndRegister() noexcept
        {
            ResourceHolderOrphanLedger *ledger = new ResourceHolderOrphanLedger();

            OrphanLedgerDrainRegistry::Instance().Register(&DrainThunk, ledger);
            return ledger;
        }

        static bool DrainThunk(void *user, uint32 &residue) noexcept
        {
            return user ? static_cast<const ResourceHolderOrphanLedger *>(user)->PendingAndReport(residue)
                        : false;
        }

        void NoteOverflow(const uint64 owner_id) noexcept
        {
            const int bucket = FindOverflowBucket(owner_id);

            if (bucket >= 0)
            {
                ++overflow_owners[bucket].count;
                return;
            }

            if (overflow_owner_count < kMaxOwnerBuckets)
            {
                overflow_owners[overflow_owner_count].owner_id = owner_id;
                overflow_owners[overflow_owner_count].count    = 1;
                ++overflow_owner_count;
                return;
            }

            // 连 owner 都记不下：保留为全局未知残留，绝不冒名归给别的 owner。
            ++overflow_unattributed;
        }

        int FindOverflowBucket(const uint64 owner_id) const noexcept
        {
            for (int i = 0; i < overflow_owner_count; ++i)
                if (overflow_owners[i].owner_id == owner_id)
                    return i;

            return -1;
        }

        void RemoveOverflowBucket(const int index) noexcept
        {
            if (index < 0 || index >= overflow_owner_count)
                return;

            --overflow_owner_count;
            overflow_owners[index] = overflow_owners[overflow_owner_count];
            overflow_owners[overflow_owner_count] = OwnerOverflow();
        }

        /// 消费**指定**凭据；不存在的凭据是空操作（绝不改为扣别人的名额）。
        /// @return true = 该凭据确实存在并被消费（这条记录有容量保证）。
        bool ConsumeReservationLocked(const OrphanReservation reservation) noexcept
        {
            if (reservation == 0)
                return false;

            for (int i = reservations.GetCount() - 1; i >= 0; --i)
                if (reservations[i] == reservation)
                {
                    reservations.Delete(i, 1);
                    return true;
                }

            return false;
        }

        uint32 PendingCountLocked() const noexcept
        {
            uint32 count = static_cast<uint32>(records.GetCount()) + overflow_unattributed;

            for (int i = 0; i < overflow_owner_count; ++i)
                count += overflow_owners[i].count;

            return count;
        }

        mutable hgl::Mutex lock;
        ValueArray<OrphanRecord> records;

        /// 已由发行方预留、尚未被记录消费的容量凭据（不参与「未履行」计数）。
        ValueArray<OrphanReservation> reservations;
        OrphanReservation next_reservation_token = 0;

        /// 测试注入：快照/报告路径强制失败。
        bool inject_snapshot_failure = false;

        OwnerOverflow overflow_owners[kMaxOwnerBuckets];
        int           overflow_owner_count  = 0;
        uint32        overflow_unattributed = 0;
    };

    /**
     * 宿主收尾：遍历所有 Tag 的台账，**只报告**尚未履行的责任（不消费）。
     *
     * 这是「台账不是退休」的直接体现：关闭时能做的只有如实发现与上报，
     * 清空记录会让晚到的责任重新变成「只进不出」，也会让报告看起来干净。
     *
     * @return false = 无法完整查询（注册不完整或快照失败）：调用方必须按
     *         不可判定/未收敛处理，不得当成「没有残留」。
     */
    inline bool DrainAllRegisteredOrphanLedgers(uint32 &residue) noexcept
    {
        return OrphanLedgerDrainRegistry::Instance().PendingAll(residue);
    }
}//namespace hgl
