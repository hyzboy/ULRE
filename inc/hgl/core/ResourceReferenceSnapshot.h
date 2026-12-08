#pragma once

/**
 * 资源引用快照簿（rh8-dangling-audit）
 *
 * 账本（`ResourceTelemetryLedger`）只知道「每个大类解析失败过多少次」，那是**被
 * 解析过**的句柄才会留下的痕迹。一个实体从加载那天起就握着已退休的句柄、却从来
 * 没有拿它去解析过，账本上永远是 0 —— 这正是迁移计划 §7.4 记下的缺口。
 *
 * 本设施补的是另一半事实：**谁此刻握着什么**。
 *
 * 边界契约（与账本一致，不可放宽）：
 *
 *  1. **写侧单线程**：`Publish` / `Retire` 必须在拥有这些持有者的线程（世界线程）
 *     调用。簿的互斥量只串行化簿自身，不替调用方保证持有者在拷贝期间不被改写。
 *  2. **读侧任意线程**：`GetSnapshot` 只读；全部世界的条目与顶层合计取自**同一次
 *     加锁**，因此读到的是一份不可变快照，不会看到半个世界的更新。
 *  3. **不持有任何裸指针**：世界用单调序号标识，持有者用「槽号 + 代际」标识，
 *     站点用静态字符串标签。快照可以安全地跨线程、跨帧、进协议。
 *  4. **只观测、不解析**：判定走 `ResourceAuthority::IsLiveRaw`，不取载荷、不累加
 *     `unleased_peek`、不累加 `stale_resolve`。审计不得改变被审计的计数。
 *  5. **有界**：世界数与每世界条目数都有上限；超限时照样发布，但把「不完整」如实
 *     标出来（`truncated`），而不是静默丢弃后声称干净。
 */

#include <hgl/core/ResourceAuthority.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/type/ValueArray.h>
#include <hgl/sync/Mutex.h>

namespace hgl
{
    /// 一条「此刻正被握着」的引用。`site` 必须是静态字符串字面量。
    struct ResourceReferenceSite
    {
        ResourceRef ref;
        uint64      world  = 0;
        uint64      holder = 0;
        const char *site   = "";
    };

    /// 持有者身份：实体槽号在高 32 位、代际在低 32 位。**不是地址**。
    inline uint64 MakeResourceHolderId(const uint32 index, const uint32 generation) noexcept
    {
        return (static_cast<uint64>(index) << 32) | static_cast<uint64>(generation);
    }

    /// 一次加锁取到的全部世界合并视图。
    struct ResourceReferenceSnapshot
    {
        ValueArray<ResourceReferenceSite> sites;
        uint64 sequence   = 0;
        uint32 publishers = 0;
        bool   truncated  = false;
    };

    class ResourceReferenceBook
    {
    public:

        static constexpr int kMaxWorlds        = 16;
        static constexpr int kMaxSitesPerWorld = 4096;

    private:

        struct WorldEntry
        {
            uint64 world    = 0;
            bool   used     = false;
            bool   complete = true;

            ValueArray<ResourceReferenceSite> sites;
        };

        WorldEntry worlds[kMaxWorlds];

        uint64 next_world       = 1;
        uint64 sequence         = 0;
        uint64 publish_rejected = 0;

        mutable hgl::Mutex lock;

        WorldEntry *FindWorld(const uint64 world)
        {
            if (world == 0)
                return nullptr;

            for (int i = 0; i < kMaxWorlds; ++i)
                if (worlds[i].used && worlds[i].world == world)
                    return &worlds[i];

            return nullptr;
        }

    public:

        /// 领一个世界号。单调递增、永不复用，避免旧快照被误认成新世界。
        uint64 AllocateWorld()
        {
            hgl::MutexLock guard(&lock);

            for (int i = 0; i < kMaxWorlds; ++i)
            {
                if (worlds[i].used)
                    continue;

                worlds[i].used     = true;
                worlds[i].world    = next_world++;
                worlds[i].complete = true;
                worlds[i].sites.Clear();

                return worlds[i].world;
            }

            ++publish_rejected;
            return 0;
        }

        /**
         * 世界线程发布本帧的引用清单。`complete=false` 表示世界自己就没扫全。
         *
         * 超过每世界上限的条目不会挤掉别人：照单收下前 kMaxSitesPerWorld 条，
         * 并把本世界标成不完整，让读侧看得见「这次审计不能声称干净」。
         */
        bool Publish(const uint64 world, const ValueArray<ResourceReferenceSite> &sites, const bool complete)
        {
            hgl::MutexLock guard(&lock);

            WorldEntry *entry = FindWorld(world);

            if (!entry)
            {
                ++publish_rejected;
                return false;
            }

            entry->sites.Clear();

            const int count = sites.GetCount();
            const int kept  = count > kMaxSitesPerWorld ? kMaxSitesPerWorld : count;

            for (int i = 0; i < kept; ++i)
                entry->sites.Add(sites[i]);

            entry->complete = complete && kept == count;

            ++sequence;
            return true;
        }

        /// 世界关闭：整条注销。此后旧世界号不再被接受，也不会复活。
        bool Retire(const uint64 world)
        {
            hgl::MutexLock guard(&lock);

            WorldEntry *entry = FindWorld(world);

            if (!entry)
                return false;

            entry->sites.Clear();
            entry->used     = false;
            entry->world    = 0;
            entry->complete = true;

            ++sequence;
            return true;
        }

        ResourceReferenceSnapshot GetSnapshot() const
        {
            hgl::MutexLock guard(&lock);

            ResourceReferenceSnapshot snapshot;

            for (int i = 0; i < kMaxWorlds; ++i)
            {
                const WorldEntry &entry = worlds[i];

                if (!entry.used)
                    continue;

                ++snapshot.publishers;

                if (!entry.complete)
                    snapshot.truncated = true;

                for (int j = 0; j < entry.sites.GetCount(); ++j)
                    snapshot.sites.Add(entry.sites[j]);
            }

            snapshot.sequence = sequence;
            return snapshot;
        }

        uint32 GetPublisherCount() const
        {
            hgl::MutexLock guard(&lock);

            uint32 count = 0;

            for (int i = 0; i < kMaxWorlds; ++i)
                if (worlds[i].used)
                    ++count;

            return count;
        }

        uint64 GetPublishRejected() const
        {
            hgl::MutexLock guard(&lock);
            return publish_rejected;
        }

        /// 只供测试复位。世界号计数器不复位，避免新旧身份混淆。
        void Reset()
        {
            hgl::MutexLock guard(&lock);

            for (int i = 0; i < kMaxWorlds; ++i)
            {
                worlds[i].sites.Clear();
                worlds[i].used     = false;
                worlds[i].world    = 0;
                worlds[i].complete = true;
            }

            sequence         = 0;
            publish_rejected = 0;
        }
    };

    inline ResourceReferenceBook &GetResourceReferenceBook()
    {
        static ResourceReferenceBook book;
        return book;
    }

    /// 一条引用的判定结果。只有 Live 与 InvalidReference 不算悬垂。
    enum class ResourceReferenceStatus : uint8
    {
        Live,               ///< 域在册、类型相符、槽位与代际都还活着
        DanglingSlot,       ///< 域还在，但这个槽位已退休或代际已翻新
        AuthorityAbsent,    ///< 域根本没登记（owner 已析构或从未登记）
        KindMismatch,       ///< 域在册，但登记的大类与引用自称的不符
        InvalidReference,   ///< 空引用/结构非法：本来就没握东西，不是悬垂
    };

    inline const char *GetResourceReferenceStatusName(const ResourceReferenceStatus status) noexcept
    {
        switch (status)
        {
            case ResourceReferenceStatus::Live:             return "live";
            case ResourceReferenceStatus::DanglingSlot:     return "dangling_slot";
            case ResourceReferenceStatus::AuthorityAbsent:  return "authority_absent";
            case ResourceReferenceStatus::KindMismatch:     return "kind_mismatch";
            default:                                        return "invalid_reference";
        }
    }

    inline bool IsDanglingResourceReferenceStatus(const ResourceReferenceStatus status) noexcept
    {
        return status == ResourceReferenceStatus::DanglingSlot
            || status == ResourceReferenceStatus::AuthorityAbsent
            || status == ResourceReferenceStatus::KindMismatch;
    }

    /**
     * 判定一条引用。全程只读：不解析载荷、不计数、不推迟回收。
     *
     * 判据顺序刻意与 `ResolveLiveResource` 一致，这样审计说「活着」的，业务真去
     * 解析就一定拿得到；审计说「悬垂」的，业务解析必定失败。
     */
    inline ResourceReferenceStatus ClassifyResourceReference(const ResourceRef &ref)
    {
        if (!ref.IsStructureValid())
            return ResourceReferenceStatus::InvalidReference;

        SharedPtr<ResourceAuthority> authority = GetResourceAuthorityDirectory().Find(ref.high);

        if (!authority)
            return ResourceReferenceStatus::AuthorityAbsent;

        if (authority->Kind() != ref.Kind())
            return ResourceReferenceStatus::KindMismatch;

        if (!authority->IsLiveRaw(ref.low, ref.high))
            return ResourceReferenceStatus::DanglingSlot;

        return ResourceReferenceStatus::Live;
    }
}//namespace hgl