#pragma once

/**
 * ResourceDomain —— 资源注册域：128 位句柄中 `domain_id` 的权威来源（rh1-domain）。
 *
 * 一个「域」代表**一个注册表实例 / 一个所有权域**。域身份必须满足：
 *
 *   1. 进程内唯一：两个 Registry 实例、同一实例的两次登记都不能得到相同 id；
 *   2. 永不复用：域关闭后 id 也不能再次发出，否则旧句柄会命中新资源；
 *   3. 携带来源信息：kind、policy、context、world、device generation，用于判定
 *      「这张表属于哪台设备/哪个世界」，而不是靠调用方记忆；
 *   4. 存储不随创建/关闭次数增长：已关闭的条目可以被回收，id 不复用即可保证安全。
 *
 * 关于第 4 点（本文件的核心修正）：旧实现用固定 4096 条、关闭后仍保留的墓碑，
 * 反复创建/关闭渲染通道最终会把目录耗光。修正后的规则是：
 *
 *   · id 由单调计数发出，**永不重复**；条目只是 id 的缓存；
 *   · `Closed` 条目可被 `ReclaimClosed()` 回收（分配时自动尝试）；
 *   · 回收后该条目变为 `Invalid`，旧 id 因「找不到匹配条目」而被拒绝——
 *     这仍然是 fail-closed，因为拒绝解析不需要保留墓碑；
 *   · 真正的容量耗尽只发生在「所有条目都是 Alive/Closing」时。
 *
 * policy 语义（不靠 `generation == 0` 猜测）：
 *
 *   CpuOnly     ：不带设备语义；context/world/device_generation 必须全为 0。
 *   DeviceBound ：绑定到一台设备（context_id ≠ 0、device_generation ≠ 0），
 *                 world_id 可为 0 表示设备级共享。
 *   WorldBound  ：绑定到某个世界（context/world/device_generation 均 ≠ 0）。
 *
 * 线程契约：分配、关闭、回收可跨线程调用，内部以一把阻塞互斥串行化元数据写入；
 * `Query`/`IsAlive`/`GetDeviceGeneration` 只读，不加锁，使用原子读。
 * 只允许一个**权威**实例参与生产解析（`GetResourceDomainRegistry()`）；测试可另建
 * 局部实例验证容量与隔离，但不得与权威实例混用同一批句柄。
 */

#include <hgl/CoreType.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/sync/Atomic.h>
#include <hgl/sync/Mutex.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl
{
    /// 域身份。0 = 无效；有效值单调递增、永不复用。
    using ResourceDomainId = uint64;

    inline constexpr ResourceDomainId kInvalidResourceDomain = 0;

    /// 域生命周期。`Closed` 与 `Closing` 都**不允许**新资源登记或新解析成功。
    enum class ResourceDomainState : uint8
    {
        Invalid = 0,    ///< 条目空闲（从未使用，或已回收）
        Alive,          ///< 可登记、可解析
        Closing,        ///< 已请求关闭：禁止新登记，允许已登记资源收敛
        Closed,         ///< 已关闭：任何解析都必须失败；条目可回收
    };

    inline const char * GetResourceDomainStateName(const ResourceDomainState state) noexcept
    {
        switch (state)
        {
            case ResourceDomainState::Invalid:  return "Invalid";
            case ResourceDomainState::Alive:    return "Alive";
            case ResourceDomainState::Closing:  return "Closing";
            case ResourceDomainState::Closed:   return "Closed";
        }
        return "Unknown";
    }

    /// 域绑定策略。显式声明，不允许由 device_generation==0 反推。
    enum class ResourceDomainPolicy : uint8
    {
        Invalid = 0,
        CpuOnly,        ///< 无设备语义
        DeviceBound,    ///< 绑定设备（context + generation）
        WorldBound,     ///< 绑定世界（context + world + generation）
    };

    inline const char * GetResourceDomainPolicyName(const ResourceDomainPolicy policy) noexcept
    {
        switch (policy)
        {
            case ResourceDomainPolicy::Invalid:     return "Invalid";
            case ResourceDomainPolicy::CpuOnly:     return "CpuOnly";
            case ResourceDomainPolicy::DeviceBound: return "DeviceBound";
            case ResourceDomainPolicy::WorldBound:  return "WorldBound";
        }
        return "Unknown";
    }

    /**
     * 域登记参数。
     *
     * 构造必须走工厂函数，避免「忘了填 policy」被默认值掩盖：
     *   `ResourceDomainDesc::CpuOnly(kind)`
     *   `ResourceDomainDesc::Device(kind, context_id, device_generation)`
     *   `ResourceDomainDesc::World(kind, context_id, world_id, device_generation)`
     */
    struct ResourceDomainDesc
    {
        ResourceKind         kind              = ResourceKind::Invalid;
        ResourceDomainPolicy policy            = ResourceDomainPolicy::Invalid;
        uint64               context_id        = 0;
        uint64               world_id          = 0;
        uint64               device_generation = 0;   ///< 完整 64 位，不截断

        static ResourceDomainDesc CpuOnly(const ResourceKind kind) noexcept
        {
            ResourceDomainDesc d;
            d.kind   = kind;
            d.policy = ResourceDomainPolicy::CpuOnly;
            return d;
        }

        static ResourceDomainDesc Device(const ResourceKind kind,
                                        const uint64 context_id,
                                        const uint64 device_generation) noexcept
        {
            ResourceDomainDesc d;
            d.kind              = kind;
            d.policy            = ResourceDomainPolicy::DeviceBound;
            d.context_id        = context_id;
            d.device_generation = device_generation;
            return d;
        }

        static ResourceDomainDesc World(const ResourceKind kind,
                                       const uint64 context_id,
                                       const uint64 world_id,
                                       const uint64 device_generation) noexcept
        {
            ResourceDomainDesc d;
            d.kind              = kind;
            d.policy            = ResourceDomainPolicy::WorldBound;
            d.context_id        = context_id;
            d.world_id          = world_id;
            d.device_generation = device_generation;
            return d;
        }

        /// 参数与 policy 是否自洽。任何不一致都拒绝登记，不悄悄补默认值。
        bool IsValid() const noexcept
        {
            if (!IsValidResourceKind(kind))
                return false;

            switch (policy)
            {
                case ResourceDomainPolicy::CpuOnly:
                    return context_id == 0 && world_id == 0 && device_generation == 0;

                case ResourceDomainPolicy::DeviceBound:
                    return context_id != 0 && device_generation != 0;

                case ResourceDomainPolicy::WorldBound:
                    return context_id != 0 && world_id != 0 && device_generation != 0;

                case ResourceDomainPolicy::Invalid:
                    return false;
            }

            return false;
        }
    };

    /// 域的只读快照。
    struct ResourceDomainInfo
    {
        ResourceDomainId     id                = kInvalidResourceDomain;
        ResourceKind         kind              = ResourceKind::Invalid;
        ResourceDomainPolicy policy            = ResourceDomainPolicy::Invalid;
        ResourceDomainState  state             = ResourceDomainState::Invalid;
        uint64               context_id        = 0;
        uint64               world_id          = 0;
        uint64               device_generation = 0;   ///< 完整 64 位，不截断
    };

    /**
     * 进程级域目录。
     *
     * 只负责「身份与生命周期元数据」。资源槽表、载荷、借用与提交证据都不在这里。
     */
    class ResourceDomainRegistry
    {
    public:

        /// 同时存在的域条目上限（已关闭条目会被回收，因此不是「历史分配上限」）。
        static constexpr uint32 kMaxDomains = 4096;

        /// 分配失败（容量耗尽 / 序数耗尽）时返回该值。
        static constexpr ResourceDomainId kInvalid = kInvalidResourceDomain;

    private:

        struct Entry
        {
            atom_uint32 state             {static_cast<uint32>(ResourceDomainState::Invalid)};
            atom_uint32 kind              {static_cast<uint32>(ResourceKind::Invalid)};
            atom_uint32 policy            {static_cast<uint32>(ResourceDomainPolicy::Invalid)};
            atom_uint64 id                {kInvalidResourceDomain};
            atom_uint64 context_id        {0};
            atom_uint64 world_id          {0};
            atom_uint64 device_generation {0};
        };

        Entry         entries[kMaxDomains];
        atom_uint32   capacity        {kMaxDomains};

        /// 低 32 位序数 → 条目下标 的无锁开放寻址表（空=0，墓碑=1，有效=(ordinal<<32)|(index+1)）。
        static constexpr uint32 kLookupBuckets = 16384;
        static constexpr uint32 kLookupMask    = kLookupBuckets - 1;
        static constexpr uint64 kLookupEmpty   = 0ull;
        static constexpr uint64 kLookupTomb    = 1ull;
        static constexpr uint32 kLookupRebuildThreshold = kMaxDomains;
        atom_uint64            lookup[kLookupBuckets] {};
        atom_uint32            lookup_seq {0};        ///< 奇数 = 重建中；读者据此重试，避免看到半张表
        uint32                 lookup_tombstones = 0; ///< 仅在持有 alloc_lock 时读写

        static uint32 BucketOf(const uint32 ord) noexcept
        {
            const uint64 hash = hgl::hash::FNV1aAppend(
                hgl::hash::FNV1aInit<uint64>(), ord);
            return static_cast<uint32>(hash) & kLookupMask;
        }

        void RebuildLookupLocked() noexcept
        {
            const uint32 seq = lookup_seq.load(std::memory_order_relaxed);
            lookup_seq.store(seq | 1u, std::memory_order_release);

            for (uint32 i = 0; i < kLookupBuckets; ++i)
                lookup[i].store(kLookupEmpty, std::memory_order_relaxed);
            lookup_tombstones = 0;

            const uint32 cap = capacity.load();
            for (uint32 i = 0; i < cap; ++i)
            {
                if (static_cast<ResourceDomainState>(entries[i].state.load(std::memory_order_relaxed))
                        == ResourceDomainState::Invalid)
                    continue;

                const ResourceDomainId id = entries[i].id.load(std::memory_order_relaxed);
                if (id != kInvalidResourceDomain)
                    InsertLookup(id, i);
            }

            lookup_seq.store((seq & ~1u) + 2u, std::memory_order_release);
        }

        void InsertLookup(const ResourceDomainId id, const uint32 entry_index) noexcept
        {
            const uint32 ord = static_cast<uint32>(id);
            const uint64 packed = (static_cast<uint64>(ord) << 32)
                                | static_cast<uint64>(entry_index + 1u);
            uint32 bucket = BucketOf(ord);

            for (uint32 probe = 0; probe < kLookupBuckets; ++probe)
            {
                const uint64 cur = lookup[bucket].load(std::memory_order_relaxed);
                if (cur == kLookupEmpty || cur == kLookupTomb)
                {
                    lookup[bucket].store(packed, std::memory_order_release);
                    return;
                }
                bucket = (bucket + 1u) & kLookupMask;
            }
        }

        void RemoveLookup(const ResourceDomainId id) noexcept
        {
            const uint32 ord = static_cast<uint32>(id);
            uint32 bucket = BucketOf(ord);

            for (uint32 probe = 0; probe < kLookupBuckets; ++probe)
            {
                const uint64 cur = lookup[bucket].load(std::memory_order_relaxed);
                if (cur == kLookupEmpty)
                    return;
                if (cur != kLookupTomb && (cur >> 32) == ord)
                {
                    lookup[bucket].store(kLookupTomb, std::memory_order_release);
                    ++lookup_tombstones;
                    return;
                }
                bucket = (bucket + 1u) & kLookupMask;
            }
        }

        /**
         * 元数据分配锁（阻塞互斥）。
         *
         * 不能用有界自旋：超时返回 `kInvalid` 会把锁竞争报告成「域容量耗尽」，
         * 让一次正常的资源创建看起来像配置不足，并污染 `exhausted_count`。
         * 分配不是热路径，等待由调度器决定；只读查询仍走原子量、不加锁。
         */
        mutable hgl::Mutex alloc_lock;
        atom_uint64   next_ordinal    {0};   ///< 已发出的 id 序号（0 起，单调）
        atom_uint64   exhausted_count {0};
        atom_uint64   reclaimed_count {0};

        /// 本实例的进程内唯一序号（高 32 位）。
        uint64        instance_serial = 0;

        /// 低 32 位可发出的最大序数（ordinal + 1 必须落在 uint32 内）。
        static constexpr uint64 kMaxOrdinal = 0xFFFFFFFEull;

        static uint64 AllocateInstanceSerial() noexcept
        {
            static atom_uint64 counter {1};
            return counter.fetch_add(1);
        }

        /// 在持有 alloc_lock 时调用：找一个空条目；没有则回收一个 Closed 条目。
        Entry *TakeFreeEntry() noexcept
        {
            const uint32 cap = capacity.load();

            for (uint32 i = 0; i < cap; ++i)
            {
                if (static_cast<ResourceDomainState>(entries[i].state.load())
                        == ResourceDomainState::Invalid)
                    return &entries[i];
            }

            // 没有空闲条目：回收已关闭的（id 不复用，因此安全）。
            for (uint32 i = 0; i < cap; ++i)
            {
                if (static_cast<ResourceDomainState>(entries[i].state.load())
                        == ResourceDomainState::Closed)
                {
                    RemoveLookup(entries[i].id.load(std::memory_order_acquire));
                    entries[i].id.store(kInvalidResourceDomain);
                    entries[i].state.store(static_cast<uint32>(ResourceDomainState::Invalid),
                                           std::memory_order_release);
                    reclaimed_count.fetch_add(1);
                    return &entries[i];
                }
            }

            return nullptr;
        }

    public:

        ResourceDomainRegistry()
        {
            instance_serial = AllocateInstanceSerial();

            // 高 32 位耗尽 ⇒ 本实例不可用（fail-closed：绝不退回可碰撞的 id）。
            if (instance_serial >= (1ull << 32))
                instance_serial = 0;
        }

        ResourceDomainRegistry(const ResourceDomainRegistry &) = delete;
        ResourceDomainRegistry &operator=(const ResourceDomainRegistry &) = delete;

    public:

        /**
         * 在**任何分配发生前**收缩条目容量（仅测试用）。
         *
         * 一旦已分配过域，本函数拒绝并返回 false —— 缩小容量不得让既有 id 失效。
         */
        bool SetCapacityBeforeUse(const uint32 new_capacity) noexcept
        {
            if (new_capacity == 0 || new_capacity > kMaxDomains)
                return false;

            if (next_ordinal.load() != 0)
                return false;

            capacity.store(new_capacity);
            return true;
        }

        uint32 Capacity() const noexcept { return capacity.load(); }

        /**
         * 分配一个新域。
         *
         * 失败条件：参数不自洽 / 未知 kind / 实例序号耗尽 / 全部条目都是 Alive 或
         * Closing（此时无法安全回收）。失败**不消耗** id 序号。
         *
         * @return 有效 id；失败返回 0（并累加 exhausted_count）
         */
        ResourceDomainId Allocate(const ResourceDomainDesc &desc) noexcept
        {
            if (!desc.IsValid())
                return kInvalid;

            if (instance_serial == 0)
            {
                exhausted_count.fetch_add(1);
                return kInvalid;
            }

            // 分配不是热路径；用一个互斥把「选条目 + 发 id + 发布」变成原子操作，
            // 避免两个线程拿到同一条目或同一个 id。阻塞等待，不把竞争当容量耗尽。
            hgl::MutexLock guard(&alloc_lock);

            Entry *entry = TakeFreeEntry();
            if (!entry)
            {
                exhausted_count.fetch_add(1);
                return kInvalid;
            }

            const uint64 ordinal = next_ordinal.load();
            if (ordinal > kMaxOrdinal)
            {
                // 低 32 位序数耗尽：本实例停止发新身份，绝不回绕。
                exhausted_count.fetch_add(1);
                return kInvalid;
            }

            next_ordinal.store(ordinal + 1);

            const ResourceDomainId id = (instance_serial << 32) | (ordinal + 1u);

            // 先写全部元数据，再发布 Alive：读者看到 Alive 时字段必然已就绪。
            entry->id.store(id);
            entry->kind.store(static_cast<uint32>(desc.kind));
            entry->policy.store(static_cast<uint32>(desc.policy));
            entry->context_id.store(desc.context_id);
            entry->world_id.store(desc.world_id);
            entry->device_generation.store(desc.device_generation);
            entry->state.store(static_cast<uint32>(ResourceDomainState::Alive),
                               std::memory_order_release);
            InsertLookup(id, static_cast<uint32>(entry - entries));
            if (lookup_tombstones >= kLookupRebuildThreshold)
                RebuildLookupLocked();

            return id;
        }

        /**
         * 绑定完整设备代际。仅 `Alive` 域可改。
         *
         * 设备重建应分配**新域**；本接口用于同一域在设备代际推进时的显式更新。
         */
        bool SetDeviceGeneration(const ResourceDomainId id, const uint64 generation) noexcept
        {
            Entry *entry = FindAlive(id);
            if (!entry)
                return false;

            // CpuOnly 域不携带设备语义：写入代际会让 policy 变成谎言。
            if (static_cast<ResourceDomainPolicy>(entry->policy.load())
                    == ResourceDomainPolicy::CpuOnly)
                return false;

            entry->device_generation.store(generation);
            return true;
        }

        /// 读取完整设备代际；域不存在/从未分配返回 false。Closed 仍可读（供旧句柄判定）。
        bool GetDeviceGeneration(const ResourceDomainId id, uint64 &out_generation) const noexcept
        {
            const Entry *entry = Find(id);
            if (!entry)
                return false;

            if (static_cast<ResourceDomainState>(entry->state.load()) == ResourceDomainState::Invalid)
                return false;

            out_generation = entry->device_generation.load();
            return true;
        }

        bool IsAlive(const ResourceDomainId id) const noexcept
        {
            return FindAlive(id) != nullptr;
        }

        /// 一次查找同时完成「域 Alive」与「完整设备代际一致」两项校验（解析热路径用）。
        bool IsAliveWithDeviceGeneration(const ResourceDomainId id,
                                         const uint64 expected_generation) const noexcept
        {
            const Entry *entry = FindAlive(id);
            if (!entry)
                return false;

            return entry->device_generation.load() == expected_generation;
        }

        /// 取只读快照。域从未分配（或已被回收）返回 false。
        bool Query(const ResourceDomainId id, ResourceDomainInfo &out) const noexcept
        {
            const Entry *entry = Find(id);
            if (!entry)
                return false;

            const auto state = static_cast<ResourceDomainState>(entry->state.load());
            if (state == ResourceDomainState::Invalid)
                return false;

            out.id                = id;
            out.kind              = static_cast<ResourceKind>(entry->kind.load());
            out.policy            = static_cast<ResourceDomainPolicy>(entry->policy.load());
            out.state             = state;
            out.context_id        = entry->context_id.load();
            out.world_id          = entry->world_id.load();
            out.device_generation = entry->device_generation.load();
            return true;
        }

        /// `Alive → Closing`。幂等：已在 Closing 返回 true；已 Closed 返回 false。
        bool BeginClose(const ResourceDomainId id) noexcept
        {
            Entry *entry = Find(id);
            if (!entry)
                return false;

            uint32 expected = static_cast<uint32>(ResourceDomainState::Alive);
            if (entry->state.compare_exchange_strong(expected,
                    static_cast<uint32>(ResourceDomainState::Closing)))
                return true;

            return expected == static_cast<uint32>(ResourceDomainState::Closing);
        }

        /// `Alive/Closing → Closed`。已 Closed 返回 false（重复关闭可判定）。
        bool MarkClosed(const ResourceDomainId id) noexcept
        {
            Entry *entry = Find(id);
            if (!entry)
                return false;

            uint32 expected = static_cast<uint32>(ResourceDomainState::Alive);
            if (entry->state.compare_exchange_strong(expected,
                    static_cast<uint32>(ResourceDomainState::Closed)))
                return true;

            expected = static_cast<uint32>(ResourceDomainState::Closing);
            return entry->state.compare_exchange_strong(expected,
                    static_cast<uint32>(ResourceDomainState::Closed));
        }

        /**
         * 回收全部已关闭条目（帧边界/关闭后调用）。返回本次回收数量。
         *
         * 回收不使任何 id 重新有效：旧 id 会因「没有匹配条目」而被拒绝。
         */
        uint32 ReclaimClosed() noexcept
        {
            hgl::MutexLock guard(&alloc_lock);

            uint32 reclaimed = 0;
            const uint32 cap = capacity.load();

            for (uint32 i = 0; i < cap; ++i)
            {
                if (static_cast<ResourceDomainState>(entries[i].state.load())
                        != ResourceDomainState::Closed)
                    continue;

                RemoveLookup(entries[i].id.load(std::memory_order_acquire));
                entries[i].id.store(kInvalidResourceDomain);
                entries[i].state.store(static_cast<uint32>(ResourceDomainState::Invalid),
                                       std::memory_order_release);
                ++reclaimed;
            }

            if (lookup_tombstones >= kLookupRebuildThreshold)
                RebuildLookupLocked();

            if (reclaimed > 0)
                reclaimed_count.fetch_add(reclaimed);

            return reclaimed;
        }

        /// 已成功发出的域 id 总数（历史累计，不因回收而减少）。
        uint64 AllocatedCount() const noexcept { return next_ordinal.load(); }

        /// 当前仍 `Alive` 的域数量（诊断用；线性扫描）。
        uint32 ActiveCount() const noexcept
        {
            const uint32 cap = capacity.load();
            uint32 active = 0;

            for (uint32 i = 0; i < cap; ++i)
                if (static_cast<ResourceDomainState>(entries[i].state.load())
                        == ResourceDomainState::Alive)
                    ++active;

            return active;
        }

        /// 条目回收次数（诊断用：非 0 表示条目复用，但 id 未复用）。
        uint64 ReclaimedCount() const noexcept { return reclaimed_count.load(); }

        /// 容量/序数耗尽导致的失败次数（非 0 表示配置不足或泄漏）。
        uint64 ExhaustedCount() const noexcept { return exhausted_count.load(); }

    private:

        Entry *Find(const ResourceDomainId id) noexcept
        {
            if (id == kInvalidResourceDomain)
                return nullptr;

            // 高 32 位必须是本实例序号：其它 Registry 实例的域一律不承认。
            if ((id >> 32) != instance_serial)
                return nullptr;

            const uint32 ord = static_cast<uint32>(id);
            if (ord == 0)
                return nullptr;

            for (;;)
            {
                const uint32 seq = lookup_seq.load(std::memory_order_acquire);
                if ((seq & 1u) != 0)
                    continue;

                uint32 bucket = BucketOf(ord);
                Entry *found = nullptr;

                for (uint32 probe = 0; probe < kLookupBuckets; ++probe)
                {
                    const uint64 cur = lookup[bucket].load(std::memory_order_acquire);
                    if (cur == kLookupEmpty)
                        break;

                    if (cur != kLookupTomb && (cur >> 32) == ord)
                    {
                        const uint32 index = static_cast<uint32>(cur) - 1u;
                        if (index < kMaxDomains)
                        {
                            Entry *entry = &entries[index];
                            // 回收竞态：id 匹配后可能刚被清空，再确认一次。
                            if (entry->id.load(std::memory_order_acquire) == id)
                                found = entry;
                        }
                        break;
                    }

                    bucket = (bucket + 1u) & kLookupMask;
                }

                if (lookup_seq.load(std::memory_order_acquire) == seq)
                    return found;
            }
        }

        const Entry *Find(const ResourceDomainId id) const noexcept
        {
            return const_cast<ResourceDomainRegistry *>(this)->Find(id);
        }

        Entry *FindAlive(const ResourceDomainId id) noexcept
        {
            Entry *entry = Find(id);
            if (!entry)
                return nullptr;

            return static_cast<ResourceDomainState>(entry->state.load())
                        == ResourceDomainState::Alive
                     ? entry : nullptr;
        }

        const Entry *FindAlive(const ResourceDomainId id) const noexcept
        {
            return const_cast<ResourceDomainRegistry *>(this)->FindAlive(id);
        }
    };

    /// 进程级权威目录。生产解析只能使用它。
    inline ResourceDomainRegistry &GetResourceDomainRegistry() noexcept
    {
        // 进程生命周期：域关闭/注销可能发生在静态析构阶段，不能参与函数内静态
        // 析构顺序（目录先析构会让晚到的访问落到已销毁的互斥量上）。
        // 故意不析构，退出时由进程回收。
        static ResourceDomainRegistry *registry = new ResourceDomainRegistry();
        return *registry;
    }
}//namespace hgl
