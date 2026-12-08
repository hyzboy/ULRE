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
 *   · `Find` 可从任意线程调用（目录内部短自旋锁只保护条目表的登记/查找，
 *     返回的 `SharedPtr` 保证控制存储在使用期内不会析构）；
 *   · 控制存储本身的槽位读写仍遵守它的拥有者线程契约。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceControlStore.h>
#include <hgl/type/Smart.h>
#include <hgl/sync/Atomic.h>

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
        atom_uint32  lock {0};
        atom_uint32  registered_count {0};
        atom_uint64  reject_count {0};

        bool TryLock() noexcept
        {
            uint32 expected = 0;
            return lock.compare_exchange_strong(expected, 1u);
        }

        void Unlock() noexcept { lock.store(0u); }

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

            uint32 spin = 0;
            while (!TryLock())
            {
                if (++spin > (1u << 16))
                {
                    reject_count.fetch_add(1);
                    return false;
                }
            }

            bool ok = false;

            // 已在表中：拒绝重复登记。
            for (uint32 i = 0; i < kMaxEntries; ++i)
            {
                if (!entries[i].authority.valid())
                    continue;

                if (entries[i].authority->Domain() == authority->Domain())
                {
                    reject_count.fetch_add(1);
                    Unlock();
                    return false;
                }
            }

            for (uint32 i = 0; i < kMaxEntries; ++i)
            {
                if (entries[i].authority.valid())
                    continue;

                entries[i].authority = authority;
                registered_count.fetch_add(1);
                ok = true;
                break;
            }

            if (!ok)
                reject_count.fetch_add(1);

            Unlock();
            return ok;
        }

        /// 注销指定域。返回 false = 该域未登记（重复注销/从未登记）。
        bool Unregister(const uint64 domain) noexcept
        {
            if (domain == 0)
                return false;

            uint32 spin = 0;
            while (!TryLock())
            {
                if (++spin > (1u << 16))
                    return false;
            }

            bool removed = false;

            for (uint32 i = 0; i < kMaxEntries; ++i)
            {
                if (!entries[i].authority.valid())
                    continue;

                if (entries[i].authority->Domain() != domain)
                    continue;

                entries[i].authority = SharedPtr<ResourceAuthority>();
                registered_count.fetch_sub(1);
                removed = true;
                break;
            }

            Unlock();
            return removed;
        }

        /// 查找域的解析后端。返回强引用拷贝；未登记返回空。
        SharedPtr<ResourceAuthority> Find(const uint64 domain) noexcept
        {
            SharedPtr<ResourceAuthority> found;

            if (domain == 0)
                return found;

            uint32 spin = 0;
            while (!TryLock())
            {
                if (++spin > (1u << 16))
                    return found;
            }

            for (uint32 i = 0; i < kMaxEntries; ++i)
            {
                if (!entries[i].authority.valid())
                    continue;

                if (entries[i].authority->Domain() == domain)
                {
                    found = entries[i].authority;
                    break;
                }
            }

            Unlock();
            return found;
        }

        uint32 RegisteredCount() const noexcept { return registered_count.load(); }
        uint64 RejectCount() const noexcept { return reject_count.load(); }
    };

    /// 进程级权威活目录。
    inline ResourceAuthorityDirectory &GetResourceAuthorityDirectory() noexcept
    {
        static ResourceAuthorityDirectory directory;
        return directory;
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
