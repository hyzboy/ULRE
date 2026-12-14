#pragma once

/**
 * ResourceAuthority —— 句柄解析的**独立活目录**（rh1-authority-access）。
 *
 * 问题：`GenerationalSlotMap` 是注册表的成员。若调用方只持有一个句柄，想确认它
 * 是否仍有效，就必须先拿到那个注册表对象 —— 而注册表可能已经析构。基于悬空
 * owner 指针调用成员函数本身就是未定义行为，之后的任何 `域 Alive` 检查都无意义。
 *
 * 本目录把「句柄 → 控制存储」这一步从 owner 对象上剥离：
 *
 *   · 槽表绑定域时，向目录登记自己的控制存储（持强引用）；
 *   · 解析时只经目录查找，不接触任何注册表/管理器对象；
 *   · owner 析构 ⇒ 注销条目 ⇒ 旧句柄 fail-closed（不需要保留整个 owner）；
 *   · 查找返回的是控制存储的强引用拷贝，因此「拿到后 owner 立即析构」仍然安全。
 *
 * 线程契约：
 *
 *   · `Find` 可从任意线程调用（目录内部阻塞互斥只保护条目表的登记/查找，
 *     返回的 `SharedPtr` 保证控制存储在使用期内不会析构）；
 *   · 控制存储本身的槽位读写仍遵守它的拥有者线程契约。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceControlStore.h>
#include <hgl/type/Smart.h>
#include <hgl/sync/Atomic.h>
#include <hgl/sync/Mutex.h>

namespace hgl
{
    /// 类型擦除的解析后端：目录只需要「域/kind」与「按原始字解析」两件事。
    class ResourceAuthority
    {
    public:

        virtual ~ResourceAuthority() = default;

        virtual uint64 Domain() const noexcept = 0;
        virtual ResourceKind Kind() const noexcept = 0;

        /// 解析一个句柄；域非 Alive、槽位失效、代际不符都返回 nullptr。
        virtual const void *PeekRaw(const uint64 low_word, const uint64 high_word) const = 0;

        /**
         * 只判存活、**不取载荷、不计数**（rh8-dangling-audit）。
         *
         * 为什么不能用 `PeekRaw` 代替：`PeekRaw` 走 `PeekUnleased`，每次调用都会
         * 累加 `unleased_peek`。审计要逐条扫描全部持有者，若走那条路，一次审计就会
         * 把该大类的 `unleased_peek` 抬高几百，帧边界一致快照（rh8-snapshots）与
         * 生命周期画像（rh8-profile）随之失去可比性 —— 观测手段污染了被观测量。
         *
         * 判据与 `PeekRaw` 完全一致（域 Alive / 设备代际 / 槽位存活 / 代际相符），
         * 只是不返回指针、不留痕。
         */
        virtual bool IsLiveRaw(const uint64 low_word, const uint64 high_word) const = 0;
    };

    /**
     * 进程级活目录。条目数上限与域目录一致；条目注销后可被复用。
     */
    class ResourceAuthorityDirectory
    {
    public:

        static constexpr uint32 kMaxEntries = 4096;

    private:

        struct Entry
        {
            SharedPtr<ResourceAuthority> authority;
        };

        Entry        entries[kMaxEntries];

        /// 域身份 → 条目下标 的开放寻址索引（0=空，0xFFFFFFFF=墓碑，其它=index+1）。
        static constexpr uint32 kLookupBuckets = 16384;
        static constexpr uint32 kLookupMask    = kLookupBuckets - 1;
        static constexpr uint32 kLookupEmpty   = 0u;
        static constexpr uint32 kLookupTomb    = 0xFFFFFFFFu;
        uint32       lookup[kLookupBuckets] {};
        uint32       lookup_tombstones = 0;

        /**
         * 元数据互斥。用阻塞互斥而不是有界自旋：目录操作的失败只应来自真实
         * 条件（重复登记 / 目录满 / 查无此项），不得把「这次没抢到锁」压平成
         * 「域不存在」—— 那会让 `ResolveLiveResource` 与悬垂审计把竞争报告成
         * 悬垂引用，也会让一次注销超时永久泄漏一个目录条目。
         */
        mutable hgl::Mutex lock;
        atom_uint32  registered_count {0};
        atom_uint64  reject_count {0};

        static uint32 BucketOf(const uint64 domain) noexcept
        {
            const uint64 hash = hgl::hash::FNV1aAppend(
                hgl::hash::FNV1aInit<uint64>(), domain);
            return static_cast<uint32>(hash) & kLookupMask;
        }

        int FindEntryIndexLocked(const uint64 domain) const noexcept
        {
            uint32 bucket = BucketOf(domain);
            for (uint32 probe = 0; probe < kLookupBuckets; ++probe)
            {
                const uint32 cur = lookup[bucket];
                if (cur == kLookupEmpty)
                    return -1;
                if (cur != kLookupTomb)
                {
                    const uint32 index = cur - 1u;
                    if (index < kMaxEntries
                        && entries[index].authority.valid()
                        && entries[index].authority->Domain() == domain)
                        return static_cast<int>(index);
                }
                bucket = (bucket + 1u) & kLookupMask;
            }
            return -1;
        }

        void InsertLookupLocked(const uint64 domain, const uint32 index) noexcept
        {
            uint32 bucket = BucketOf(domain);
            for (uint32 probe = 0; probe < kLookupBuckets; ++probe)
            {
                const uint32 cur = lookup[bucket];
                if (cur == kLookupEmpty || cur == kLookupTomb)
                {
                    lookup[bucket] = index + 1u;
                    return;
                }
                bucket = (bucket + 1u) & kLookupMask;
            }
        }

        void RemoveLookupLocked(const uint64 domain) noexcept
        {
            uint32 bucket = BucketOf(domain);
            for (uint32 probe = 0; probe < kLookupBuckets; ++probe)
            {
                const uint32 cur = lookup[bucket];
                if (cur == kLookupEmpty)
                    return;
                if (cur != kLookupTomb)
                {
                    const uint32 index = cur - 1u;
                    if (index < kMaxEntries
                        && entries[index].authority.valid()
                        && entries[index].authority->Domain() == domain)
                    {
                        lookup[bucket] = kLookupTomb;
                        ++lookup_tombstones;
                        return;
                    }
                }
                bucket = (bucket + 1u) & kLookupMask;
            }
        }

        void RebuildLookupLocked() noexcept
        {
            for (uint32 i = 0; i < kLookupBuckets; ++i)
                lookup[i] = kLookupEmpty;
            lookup_tombstones = 0;

            for (uint32 i = 0; i < kMaxEntries; ++i)
            {
                if (entries[i].authority.valid())
                    InsertLookupLocked(entries[i].authority->Domain(), i);
            }
        }

    public:

        ResourceAuthorityDirectory() = default;

        ResourceAuthorityDirectory(const ResourceAuthorityDirectory &) = delete;
        ResourceAuthorityDirectory &operator=(const ResourceAuthorityDirectory &) = delete;

        /**
         * 登记一个域的控制存储。同一域重复登记会被拒绝（fail-closed：不允许
         * 两个后端同时声称拥有同一身份）。
         */
        bool Register(const SharedPtr<ResourceAuthority> &authority) noexcept
        {
            if (!authority || authority->Domain() == 0)
                return false;

            hgl::MutexLock guard(&lock);

            const uint64 domain = authority->Domain();

            // 已在表中：拒绝重复登记。
            if (FindEntryIndexLocked(domain) >= 0)
            {
                reject_count.fetch_add(1);
                return false;
            }

            for (uint32 i = 0; i < kMaxEntries; ++i)
            {
                if (entries[i].authority.valid())
                    continue;

                entries[i].authority = authority;
                if (lookup_tombstones >= kMaxEntries)
                    RebuildLookupLocked();
                else
                    InsertLookupLocked(domain, i);
                registered_count.fetch_add(1);
                return true;
            }

            reject_count.fetch_add(1);
            return false;
        }

        /**
         * 注销指定域。
         *
         * @return true  = 本次真的移除了条目；
         *         false = 该域本来就不在目录里（重复注销/从未登记）。
         * 阻塞互斥下不存在「锁超时」这一第三态，调用方可以据此决定是否清除
         * 本地登记标志。
         */
        bool Unregister(const uint64 domain) noexcept
        {
            if (domain == 0)
                return false;

            hgl::MutexLock guard(&lock);

            const int index = FindEntryIndexLocked(domain);
            if (index < 0)
                return false;

            RemoveLookupLocked(domain);
            entries[index].authority = SharedPtr<ResourceAuthority>();
            if (lookup_tombstones >= kMaxEntries)
                RebuildLookupLocked();
            registered_count.fetch_sub(1);
            return true;
        }

        /// 查找域的解析后端。返回强引用拷贝；未登记返回空。
        /// 阻塞互斥下「返回空」只表示尚未登记，不再混入锁竞争。
        SharedPtr<ResourceAuthority> Find(const uint64 domain) noexcept
        {
            SharedPtr<ResourceAuthority> found;

            if (domain == 0)
                return found;

            hgl::MutexLock guard(&lock);

            const int index = FindEntryIndexLocked(domain);
            if (index >= 0)
                found = entries[index].authority;

            return found;
        }

        uint32 RegisteredCount() const noexcept { return registered_count.load(); }
        uint64 RejectCount() const noexcept { return reject_count.load(); }
    };

    /// 进程级权威活目录。
    inline ResourceAuthorityDirectory &GetResourceAuthorityDirectory() noexcept
    {
        // 进程生命周期：全局/静态注册表可能在进程收尾阶段才析构并注销本域，
        // 参与函数内静态析构顺序会让「注销晚于目录析构」变成对已销毁互斥量的
        // 加锁。目录故意不析构，退出时由进程回收。
        static ResourceAuthorityDirectory *directory = new ResourceAuthorityDirectory();
        return *directory;
    }

    /// 具体类型的解析后端：持有控制存储的强引用。
    template<typename Tag, typename Payload>
    class SlotMapAuthority final : public ResourceAuthority
    {
    public:

        using Handle = ResourceHandle<Tag>;
        using Store  = ResourceControlStore<Tag, Payload>;

    private:

        SharedPtr<Store> store;

    public:

        explicit SlotMapAuthority(const SharedPtr<Store> &shared_store)
            : store(shared_store) {}

        uint64 Domain() const noexcept override
        {
            return store ? store->GetDomain() : 0;
        }

        ResourceKind Kind() const noexcept override
        {
            return Handle::Kind;
        }

        const void *PeekRaw(const uint64 low_word, const uint64 high_word) const override
        {
            if (!store)
                return nullptr;

            const Handle handle = Handle::FromRaw(low_word, high_word);

            if (!handle.IsKindOfTag())
                return nullptr;

            return store->PeekUnleased(handle);
        }

        bool IsLiveRaw(const uint64 low_word, const uint64 high_word) const override
        {
            if (!store)
                return false;

            const Handle handle = Handle::FromRaw(low_word, high_word);

            if (!handle.IsKindOfTag())
                return false;

            return store->IsAlive(handle);
        }
    };

    /**
     * 只凭句柄解析载荷的**安全入口**：经活目录，不触碰任何 owner 对象。
     *
     * 失败（域未登记 / owner 已注销 / 槽位失效 / 代际不符 / 类型不符）一律返回
     * nullptr，绝不回退到旧指针或旧行号。
     */
    template<typename Tag, typename Payload>
    inline Payload * ResolveLiveResource(const ResourceHandle<Tag> &handle) noexcept
    {
        if (!handle.IsValid() || !handle.IsKindOfTag())
            return nullptr;

        SharedPtr<ResourceAuthority> authority =
            GetResourceAuthorityDirectory().Find(handle.Domain());

        if (!authority || authority->Kind() != ResourceHandle<Tag>::Kind)
            return nullptr;

        return static_cast<Payload *>(
            const_cast<void *>(authority->PeekRaw(handle.LowWord(), handle.HighWord())));
    }
}//namespace hgl
