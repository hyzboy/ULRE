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
 * 线程安全：内部互斥；任意线程可 `Record`，消费由收尾方显式调用。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/type/ValueArray.h>
#include <hgl/sync/Atomic.h>
#include <hgl/sync/Mutex.h>
#include <hgl/log/Log.h>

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

    /// 宿主收尾时调用的台账泵动函数（返回被消费的责任条数）。
    using OrphanLedgerDrainFn = uint32 (*)(void *user);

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
                // 注册失败只影响「进程收尾自动遍历」这一条便利路径；显式
                // `DrainFor` 仍然可用，且责任本身没有丢失。
            }
        }

        /// 遍历所有已注册台账并逐条记录后清空；返回被消费的责任总数。
        uint32 DrainAll() noexcept
        {
            ValueArray<Entry> snapshot;

            {
                hgl::MutexLock guard(&lock);

                try
                {
                    snapshot = entries;
                }
                catch (...)
                {
                    return 0;   // 不复制就不消费，责任保留可重试
                }
            }

            uint32 total = 0;

            for (int i = 0; i < snapshot.GetCount(); ++i)
            {
                if (!snapshot[i].fn)
                    continue;

                total += snapshot[i].fn(snapshot[i].user);
            }

            return total;
        }
    };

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

        void Record(const uint64 owner_id, const Handle handle,
                    const uint64 serial, const uint32 index) noexcept
        {
            hgl::MutexLock guard(&lock);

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
        uint32 Drain() noexcept
        {
            hgl::MutexLock guard(&lock);

            const uint32 count = PendingCountLocked();

            records.Clear();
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

            try
            {
                ValueArray<OrphanRecord> keep;
                ValueArray<OrphanRecord> taken;

                keep.Reserve(records.GetCount());

                for (int i = 0; i < records.GetCount(); ++i)
                {
                    const OrphanRecord &rec = records[i];

                    if (rec.owner_id != owner_id)
                        keep.Add(rec);
                    else
                        taken.Add(rec);
                }

                const int bucket = FindOverflowBucket(owner_id);
                uint32 overflow_taken = 0;

                if (bucket >= 0)
                {
                    overflow_taken = overflow_owners[bucket].count;
                    RemoveOverflowBucket(bucket);
                }

                // 先落台账再交身份：即便调用方随后的记录失败，也不会在台账里
                // 留下「已被消费」的假象而身份却没人看见。
                records = keep;

                if (out)
                    *out = taken;

                return static_cast<uint32>(taken.GetCount()) + overflow_taken;
            }
            catch (...)
            {
                // 分配失败不消费任何责任；台账原样保留，下一轮可重试。
                return 0;
            }
        }

        /// 宿主收尾：逐条记录后被消费；返回条数。
        uint32 DrainAndReport() noexcept
        {
            ValueArray<OrphanRecord> taken;
            uint32 overflow_total = 0;

            {
                hgl::MutexLock guard(&lock);

                if (records.GetCount() == 0 && PendingCountLocked() == 0)
                    return 0;

                try
                {
                    taken = records;
                }
                catch (...)
                {
                    return 0;   // 不复制就不消费
                }

                overflow_total = PendingCountLocked() - static_cast<uint32>(records.GetCount());

                records.Clear();
                overflow_owner_count  = 0;
                overflow_unattributed = 0;
            }

            if (overflow_total != 0)
                GLogError(u8"[CLOSE] 孤儿份额台账溢出 %u 条（无身份明细）："
                          u8"它们同样未被履行，必须按未收敛处理", overflow_total);

            for (int i = 0; i < taken.GetCount(); ++i)
                GLogWarning(u8"[CLOSE] 未履行的份额归还责任（注册表已消亡，无法再退休）："
                            u8"owner=%llu handle=%llu/%llu serial=%llu index=%u",
                            static_cast<unsigned long long>(taken[i].owner_id),
                            static_cast<unsigned long long>(taken[i].handle.LowWord()),
                            static_cast<unsigned long long>(taken[i].handle.HighWord()),
                            static_cast<unsigned long long>(taken[i].serial),
                            taken[i].index);

            return static_cast<uint32>(taken.GetCount()) + overflow_total;
        }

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

        static uint32 DrainThunk(void *user) noexcept
        {
            return user ? static_cast<ResourceHolderOrphanLedger *>(user)->DrainAndReport() : 0u;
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

        uint32 PendingCountLocked() const noexcept
        {
            uint32 count = static_cast<uint32>(records.GetCount()) + overflow_unattributed;

            for (int i = 0; i < overflow_owner_count; ++i)
                count += overflow_owners[i].count;

            return count;
        }

        mutable hgl::Mutex lock;
        ValueArray<OrphanRecord> records;

        OwnerOverflow overflow_owners[kMaxOwnerBuckets];
        int           overflow_owner_count  = 0;
        uint32        overflow_unattributed = 0;
    };

    /// 宿主收尾：遍历所有 Tag 的台账并逐条记录后清空。
    inline uint32 DrainAllRegisteredOrphanLedgers() noexcept
    {
        return OrphanLedgerDrainRegistry::Instance().DrainAll();
    }
}//namespace hgl
