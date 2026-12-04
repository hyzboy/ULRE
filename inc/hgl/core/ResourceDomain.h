#pragma once

/**
 * ResourceDomain —— 资源注册域身份：`ResourceHandle` 的**身份作用域**。
 *
 * 为什么需要它（R0 审计结论）：
 *   只靠 `(kind, index, generation, device_generation)` 无法区分「两个同类型注册表」，
 *   也无法区分「注册表销毁后重建」。两者的分配序列完全可以相同，于是两个真正无关的
 *   资源会得到**相同的值**，跨表持有旧句柄就会静默命中别人的对象。
 *
 * 本类的解法：给每个注册表实例（所有权域）发一个**进程内唯一且永不复用**的
 * `domain_id`。句柄带上它，解析时先确认域身份，再谈槽位代际。
 *
 * 契约：
 *   - `domain_id == 0` 无效；有效 id = 分配序号 + 1，**单调递增，绝不减、绝不复用**；
 *   - 分配的 id 与容量无关：即使表项被关闭成 tombstone，id 也不会被下一个请求拿走；
 *   - 容量耗尽 ⇒ 返回 0 并计 `exhausted_count`，**不消耗**任何已承诺身份，
 *     调用方必须显式处理（禁止静默回绕、禁止复用旧 id）；
 *   - 设备代际是**完整 64 位**，不截断（旧的 16 位布局会丢高位）；
 *   - 域不可复制（`ResourceDomainRegistry` 禁止拷贝/移动复制状态）。
 *
 * 为什么要 tombstone：句柄可能比资源活得久。若关闭后立刻扔掉域记录，新域复用同一
 * id 位就会让旧句柄「复活」。保留 `Closing/Closed` 状态并永不回收 id，才能让
 * 「已关闭」成为可判定的确定结论。
 *
 * 线程契约：分配与状态迁移可在任意线程调用（内部为原子操作）；`Query` 不加锁。
 * 只允许有一个**权威**实例参与解析，即 `GetResourceDomainRegistry()`。
 * 测试可另建局部实例验证容量/耗尽，但不得与权威实例混用同一进程的句柄。
 */

#include <hgl/CoreType.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/sync/Atomic.h>

namespace hgl
{
    /// 域身份。0 = 无效；有效值单调递增、永不复用。
    using ResourceDomainId = uint64;

    inline constexpr ResourceDomainId kInvalidResourceDomain = 0;

    /// 域生命周期。`Closed` 与 `Closing` 都**不允许**新资源登记或新解析成功。
    enum class ResourceDomainState : uint8
    {
        Invalid = 0,
        Alive,      ///< 可登记、可解析
        Closing,    ///< 已请求关闭：禁止新登记，允许已登记资源收敛
        Closed,     ///< 已关闭：任何解析都必须失败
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

    /// 域的只读快照。
    struct ResourceDomainInfo
    {
        ResourceDomainId      id                = kInvalidResourceDomain;
        ResourceKind          kind              = ResourceKind::Invalid;
        ResourceDomainState   state             = ResourceDomainState::Invalid;
        uint64                device_generation = 0;   ///< 完整 64 位，不截断
    };

    /**
     * 进程级域目录。
     *
     * 注意：本类**只**负责「身份与生命周期元数据」。资源槽表、载荷、借用与提交证据
     * 都不在这里 —— 那些属于各注册表和 §3.2/§3.3 的机制。
     */
    class ResourceDomainRegistry
    {
    public:

        /// 进程内域数量上限。域是「注册表实例/所有权域」，不是「资源」，实际用量为数十级。
        static constexpr uint32 kMaxDomains = 4096;

        /// 分配失败（容量耗尽）时返回该值。
        static constexpr ResourceDomainId kInvalid = kInvalidResourceDomain;

    private:

        struct Entry
        {
            atom_uint32          state             {static_cast<uint32>(ResourceDomainState::Invalid)};
            atom_uint32          kind              {static_cast<uint32>(ResourceKind::Invalid)};
            atom_uint64          device_generation {0};
        };

        Entry         entries[kMaxDomains];
        atom_uint64   next_ordinal   {0};   ///< 本实例已分配序号；低 32 位 = ordinal + 1
        atom_uint32   capacity       {kMaxDomains};
        atom_uint64   exhausted_count{0};

        /// 本实例的进程内唯一序号（高 32 位）。不同 Registry 实例的同序号域因此不冲突。
        uint64        instance_serial = 0;

        /**
         * 进程级实例序号分配器。
         *
         * 存在理由：域 id 若只用「本实例 ordinal + 1」，两个 Registry 实例的首个域
         * 都会得到 1 —— 这正是本类要消除的身份碰撞。把实例序号放进高位，
         * 不同实例的 id 空间天然不相交，且序号**永不复用**。
         */
        static uint64 AllocateInstanceSerial() noexcept
        {
            static atom_uint64 counter {1};
            return counter.fetch_add(1);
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
         * 在**任何分配发生前**收缩容量（仅测试用）。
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
         * 分配一个新域并初始化元数据。
         *
         * @return 有效 id；容量耗尽返回 0（并累加 exhausted_count）。
         *         分配失败**不会**推进序号，因此下一次成功分配的 id 不会被跳过或复用。
         */
        ResourceDomainId Allocate(const ResourceKind kind) noexcept
        {
            if (kind == ResourceKind::Invalid || kind == ResourceKind::Count)
                return kInvalid;

            if (instance_serial == 0)
            {
                // 实例序号耗尽：本实例不可用。绝不退回可碰撞的 id 空间。
                exhausted_count.fetch_add(1);
                return kInvalid;
            }

            const uint32 cap = capacity.load();

            uint64 ordinal = next_ordinal.load();
            for (;;)
            {
                if (ordinal >= cap)
                {
                    exhausted_count.fetch_add(1);
                    return kInvalid;
                }

                if (next_ordinal.compare_exchange_weak(ordinal, ordinal + 1))
                    break;
                // compare_exchange_weak 失败时 ordinal 已被更新为当前值，直接重试。
            }

            const uint32 index = static_cast<uint32>(ordinal);
            Entry &entry = entries[index];

            entry.kind.store(static_cast<uint32>(kind));
            entry.device_generation.store(0);

            // 先写元数据，再发布 Alive：读者看到 Alive 时其余字段必然已就绪。
            entry.state.store(static_cast<uint32>(ResourceDomainState::Alive),
                              std::memory_order_release);

            // id = 实例序号(高 32) | (ordinal + 1)(低 32)
            // 不同 Registry 实例的 id 空间因此不相交。
            return (instance_serial << 32)
                 | (static_cast<ResourceDomainId>(ordinal) + 1u);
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

            entry->device_generation.store(generation);
            return true;
        }

        /// 读取完整设备代际；域不存在/未分配返回 false。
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

        /// 取只读快照。域从未分配过返回 false。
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
            out.state             = state;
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

        /// `Alive/Closing → Closed`。幂等。关闭后任何解析都必须失败。
        bool MarkClosed(const ResourceDomainId id) noexcept
        {
            Entry *entry = Find(id);
            if (!entry)
                return false;

            const uint32 closed = static_cast<uint32>(ResourceDomainState::Closed);
            entry->state.store(closed);
            return true;
        }

        /// 已分配（含已关闭）的域数量。
        uint64 AllocatedCount() const noexcept { return next_ordinal.load(); }

        /// 当前仍 `Alive` 的域数量（诊断用；线性扫描，只在诊断/测试路径调用）。
        uint32 ActiveCount() const noexcept
        {
            const uint32 count = static_cast<uint32>(next_ordinal.load());
            uint32 active = 0;

            for (uint32 i = 0; i < count; ++i)
                if (static_cast<ResourceDomainState>(entries[i].state.load())
                        == ResourceDomainState::Alive)
                    ++active;

            return active;
        }

        /// 容量耗尽导致的失败次数（安全指标：非 0 表示域被耗尽，必须查泄漏）。
        uint64 ExhaustedCount() const noexcept { return exhausted_count.load(); }

    private:

        Entry *Find(const ResourceDomainId id) noexcept
        {
            if (id == kInvalid)
                return nullptr;

            // 高 32 位必须是本实例序号：其它 Registry 实例的域一律不承认。
            if ((id >> 32) != instance_serial)
                return nullptr;

            const uint64 ordinal = (id & 0xFFFFFFFFull) - 1u;
            if (ordinal >= capacity.load())
                return nullptr;

            return &entries[static_cast<uint32>(ordinal)];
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

    /// 权威域目录（解析唯一真源；进程级）。
    inline ResourceDomainRegistry & GetResourceDomainRegistry() noexcept
    {
        static ResourceDomainRegistry registry;
        return registry;
    }
}//namespace hgl
