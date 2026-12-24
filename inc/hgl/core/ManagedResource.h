#pragma once

/**
 * ManagedResource / PayloadLedger —— 通用受管载荷与**唯一销毁授权**（rh2-single-owner）。
 *
 * 问题：句柄、槽表、退休队列、注册表容器都会「碰」载荷，但只有一个是它的
 * 所有者。没有显式授权时，多条路径（创建失败回滚、登记、替换、Clear/ReleaseAll、
 * 析构、队列回收）都可能各自 delete 一次 —— 重复销毁或泄漏。
 *
 * 本头提供两件东西：
 *
 *   1. `ManagedResource<Payload>` —— 单载荷的所有权状态机（Empty/Owned/
 *      Transferred/Destroyed），销毁动作交给 `hgl::AutoDelete`，本文件内不出现
 *      手写 `delete`。
 *   2. `PayloadLedger<Payload>` —— 按载荷类型唯一的**销毁授权表**。退休队列
 *      只有函数指针回调（`void(*)(void *owner, void *payload)`），回调到来时
 *      原来的环可能早已析构，所以授权信息必须比任何容器活得更久、且不依赖
 *      容器成员；表里发的是 `Ticket{index, generation}`，不是裸指针 —— 地址会
 *      被分配器复用（ABA），代际保证「旧退休记录只能销毁它当初登记的那一份
 *      载荷」，绝不可能提前销毁同址重建的新载荷。
 *
 * 约束：
 *   · 槽表/队列只持有**受管理关系**（票据），不直接 delete；
 *   · `Adopt` 在同一载荷已被登记时**拒绝**，绝不覆盖既有拥有关系；
 *   · 移动转移授权，源对象变 Empty，析构不会二次销毁；
 *   · `Destroy` 重复调用返回 `AlreadyDestroyed`，不再次析构；无授权 ID 的
 *     调用返回 `NotAuthorized` 且什么都不做。
 *
 * 全进程真正释放载荷的地方只有两处：`ManagedResource` 的 `AutoDelete` 成员与
 * `PayloadLedger::Destroy` 的 `AutoDelete` 作用域。其余位置出现 `delete` 即缺陷。
 */

#include <hgl/CoreType.h>
#include <hgl/sync/Atomic.h>
#include <hgl/sync/Mutex.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl
{
    /// 销毁/授权的结论。空与已交出都不是「销毁」，必须能区分。
    enum class ManagedDestroyResult : uint8
    {
        NoOwnership = 0,   ///< 从未拥有 / 已交出 / 查无此票据：没有可销毁的载荷
        Destroyed,         ///< 本次完成销毁（恰好一次）
        AlreadyDestroyed,  ///< 已经销毁过：不得再次析构
        NotAuthorized,     ///< 授权 ID 与当前拥有者不符：拒绝销毁
    };

    enum class ManagedState : uint8
    {
        Empty = 0,
        Owned,
        Transferred,
        Destroyed,
    };

    /**
     * @brief ManagedResource
     * @tparam Payload 被托管的载荷类型。
     *
     * CN: 单载荷所有权状态机；实际释放由 hgl::AutoDelete 完成。
     * EN: Single-payload ownership state machine; the free itself is done by
     *     hgl::AutoDelete, so no hand-written delete is needed here.
     */
    template<typename Payload>
    class ManagedResource
    {
    private:

        AutoDelete<Payload> holder;            ///< 唯一持有者（析构即销毁）
        uint64              authorize_id = 0;
        ManagedState        state        = ManagedState::Empty;

        static uint64 NextAuthorizationId() noexcept
        {
            static atom_uint64 counter {1};
            return counter.fetch_add(1);
        }

        /// 无授权尝试销毁的累计次数（可判定：拒绝必须留痕）。
        static atom_uint64 &RejectedCounter() noexcept
        {
            static atom_uint64 counter {0};
            return counter;
        }

        /**
         * 只读裸指针（不转移所有权）。`hgl::AutoDelete` 只提供非 const 的隐式转换，
         * 这里仅读取指针本身，不改动持有关系。
         */
        Payload *Raw() const noexcept { return static_cast<Payload *>(const_cast<AutoDelete<Payload> &>(holder)); }

    public:

        ManagedResource() = default;

        explicit ManagedResource(Payload *adopted)
        {
            Adopt(adopted);
        }

        ~ManagedResource()
        {
            // 析构只在仍持有时释放。已销毁/已交出的对象不再走 Destroy，
            // 否则每次正常析构都会给「无授权尝试销毁」计数添噪声。
            if (state == ManagedState::Owned)
                Destroy();
        }

        ManagedResource(const ManagedResource &) = delete;
        ManagedResource &operator=(const ManagedResource &) = delete;

        ManagedResource(ManagedResource &&other) noexcept
            : holder(other.holder.Finish()), authorize_id(other.authorize_id), state(other.state)
        {
            other.authorize_id = 0;
            other.state        = ManagedState::Empty;
        }

        ManagedResource &operator=(ManagedResource &&other) noexcept
        {
            if (this == &other)
                return *this;

            Destroy();

            holder         = other.holder.Finish();
            authorize_id   = other.authorize_id;
            state          = other.state;

            other.authorize_id = 0;
            other.state        = ManagedState::Empty;

            return *this;
        }

    public:

        /**
         * 唯一分配点：就地创建并登记所有权，调用方永远不必写 `new`。
         * `new` 的结果立刻进入 AutoDelete，构造失败也不会泄漏。
         */
        template<typename... Args>
        static ManagedResource Create(Args &&...args)
        {
            ManagedResource made;

            Payload *fresh = new Payload(std::forward<Args>(args)...);

            made.holder      = fresh;   // AutoDelete 接管：此后任何异常都不泄漏
            made.authorize_id = NextAuthorizationId();
            made.state        = ManagedState::Owned;

            return made;
        }

        /// 接管一个载荷。已拥有可用载荷时**拒绝**（覆盖会丢所有权）。
        bool Adopt(Payload *adopted) noexcept
        {
            if (!adopted)
                return false;

            if (state == ManagedState::Owned)
                return false;

            holder        = adopted;
            authorize_id  = NextAuthorizationId();
            state         = ManagedState::Owned;

            return true;
        }

        bool IsValid() const noexcept { return state == ManagedState::Owned && Raw() != nullptr; }

        Payload *Get() const noexcept { return IsValid() ? Raw() : nullptr; }

        Payload *operator->() const noexcept { return Get(); }

        ManagedState GetState() const noexcept { return state; }

        /// 唯一销毁授权 ID：随每次取用递增，换主后旧 ID 不再有效。
        uint64 AuthorizationId() const noexcept
        {
            return state == ManagedState::Owned ? authorize_id : 0;
        }

        /// 交出所有权（不销毁）。返回 nullptr 表示本对象并不拥有载荷。
        Payload *Release() noexcept
        {
            if (state != ManagedState::Owned)
                return nullptr;

            Payload *handed = holder.Finish();

            authorize_id = 0;
            state        = ManagedState::Transferred;

            return handed;
        }

        /// 替换载荷：先按授权销毁旧载荷，再接管新的（旧所有权不会丢）。
        bool Replace(Payload *adopted) noexcept
        {
            if (!adopted)
                return false;

            const ManagedDestroyResult prior = Destroy();

            if (prior == ManagedDestroyResult::NotAuthorized)
                return false;

            return Adopt(adopted);
        }

        /// 销毁一次。重复调用被拒，不会二次析构。
        ManagedDestroyResult Destroy() noexcept
        {
            if (state == ManagedState::Destroyed)
            {
                RejectedCounter().fetch_add(1);
                return ManagedDestroyResult::AlreadyDestroyed;
            }

            if (state != ManagedState::Owned || !Raw())
                return ManagedDestroyResult::NoOwnership;

            Payload *none = nullptr;
            holder = none;   // AutoDelete 的赋值即销毁旧载荷（本类唯一释放点）

            authorize_id = 0;
            state        = ManagedState::Destroyed;

            return ManagedDestroyResult::Destroyed;
        }

        /**
         * 带授权校验的销毁：ID 不符 ⇒ 什么都不做并计入拒绝。
         * 这让「谁有权销毁」成为可判定事实，而不是一句注释。
         */
        ManagedDestroyResult Destroy(const uint64 authorization) noexcept
        {
            if (state == ManagedState::Owned && authorization != authorize_id)
            {
                RejectedCounter().fetch_add(1);
                return ManagedDestroyResult::NotAuthorized;
            }

            if (state == ManagedState::Destroyed && authorization != 0)
            {
                RejectedCounter().fetch_add(1);
                return ManagedDestroyResult::AlreadyDestroyed;
            }

            return Destroy();
        }

        /// 无授权尝试销毁的累计次数（含 ID 不符与重复销毁）。
        static uint64 RejectedDestroyCount() noexcept
        {
            return RejectedCounter().load();
        }
    };

    /**
     * @brief PayloadLedger
     * @tparam Payload 载荷类型（每种类型一张表）。
     *
     * CN: 唯一销毁授权表。拥有容器（退休环、注册表）在这里登记载荷，
     *     延迟队列只持有票据；真正释放只发生在 Destroy 内的一处 AutoDelete。
     * EN: The single destruction-authority table. Owning containers register
     *     payloads here; deferred queues only carry tickets. The only actual
     *     free lives inside Destroy.
     *
     * 状态机：
     *
     *   （未登记）──Adopt──> Owned ──MarkInFlight──> InFlight ──Destroy──> Consumed
     *        │                  │                                          │
     *        │                  └──Abandon（环析构，不销毁）──>（未登记）      └─> 槽位复用（换代）
     *        └──────────────── Destroy（Owned 也可，CPU-only 路径）─────────────┘
     */
    template<typename Payload>
    class PayloadLedger
    {
    public:

        /// 票据：槽位 + 代际。generation 为 0 表示无效。
        struct Ticket
        {
            uint32 index      = 0;
            uint32 generation = 0;

            bool IsValid() const noexcept { return generation != 0; }

            bool operator==(const Ticket &other) const noexcept
            {
                return index == other.index && generation == other.generation;
            }
        };

        enum class EntryState : uint8
        {
            Free = 0,    ///< 槽位空闲，可复用
            Owned,       ///< 拥有容器仍持有载荷（可 Discard/Abandon）
            InFlight,    ///< 已交给延迟队列（只认票据）
            Consumed,    ///< 已销毁，等待槽位复用（复用即换代）
        };

        struct Stats
        {
            uint64 adopted = 0;                 ///< 成功登记
            uint64 destroyed = 0;               ///< 恰好一次的销毁
            uint64 already_destroyed = 0;       ///< 重复销毁被拒
            uint64 unknown = 0;                 ///< 查无票据/代际不符
            uint64 duplicate_adopt_rejected = 0;///< 同址重复登记被拒（单一拥有者）
            uint64 abandoned = 0;               ///< 摘除登记但未销毁（环析构）
            uint64 live = 0;                    ///< 当前在登记的载荷数
        };

    private:

        struct Entry
        {
            Payload *  payload            = nullptr;
            void *     owner              = nullptr;
            uint32     generation         = 0;
            uint32     destroyed_gen      = 0;   ///< 最近一次被销毁的代际（区分「已销毁」与「陌生票据」）
            EntryState state              = EntryState::Free;
        };

        ValueArray<Entry>             entries;
        ValueArray<uint32>            free_slots;
        UnorderedMap<uint64, uint32>  index_of;   ///< 载荷地址 → 槽位
        mutable Mutex                 lock;
        bool                          alive = true;
        Stats                         stats;

        PayloadLedger() = default;

        /// 表析构时**不销毁**任何载荷：宁可泄漏也不在退出序不定时踩已释放内存。
        ~PayloadLedger() { alive = false; }

        PayloadLedger(const PayloadLedger &) = delete;
        PayloadLedger &operator=(const PayloadLedger &) = delete;

        static uint64 KeyOf(const Payload *payload) noexcept
        {
            return static_cast<uint64>(reinterpret_cast<uintptr_t>(payload));
        }

        Entry *Slot(const uint32 index) noexcept
        {
            return static_cast<int>(index) < entries.GetCount() ? &entries[static_cast<int>(index)] : nullptr;
        }

        const Entry *Slot(const uint32 index) const noexcept
        {
            return static_cast<int>(index) < entries.GetCount() ? &entries[static_cast<int>(index)] : nullptr;
        }

        /// 票据当前是否指向有效登记（代际一致且槽位未复用）。
        Entry *LiveEntry(const Ticket ticket) noexcept
        {
            Entry *entry = Slot(ticket.index);

            if (!entry || entry->generation != ticket.generation)
                return nullptr;

            return entry->state == EntryState::Free ? nullptr : entry;
        }

        const Entry *LiveEntry(const Ticket ticket) const noexcept
        {
            const Entry *entry = Slot(ticket.index);

            if (!entry || entry->generation != ticket.generation)
                return nullptr;

            return entry->state == EntryState::Free ? nullptr : entry;
        }

        void RefreshLive() noexcept { stats.live = static_cast<uint64>(index_of.GetCount()); }

        void ReleaseSlot(Entry &entry, const uint32 index) noexcept
        {
            index_of.DeleteByKey(KeyOf(entry.payload));

            entry.payload = nullptr;
            entry.owner   = nullptr;
            entry.state   = EntryState::Free;

            free_slots.Add(index);

            RefreshLive();
        }

    public:

        /// 每种载荷类型一张表；函数级静态 ⇒ 比任何环/队列都活得久。
        static PayloadLedger &Instance()
        {
            static PayloadLedger ledger;
            return ledger;
        }

        // ── 票据编解码（用于借用队列的 void* 通道）────────────────────────

        static uint64 Encode(const Ticket ticket) noexcept
        {
            return (static_cast<uint64>(ticket.generation) << 32) | static_cast<uint64>(ticket.index);
        }

        static Ticket Decode(const uint64 encoded) noexcept
        {
            Ticket ticket;
            ticket.index      = static_cast<uint32>(encoded & 0xffffffffull);
            ticket.generation = static_cast<uint32>(encoded >> 32);
            return ticket;
        }

        static void *EncodeToPointer(const Ticket ticket) noexcept
        {
            return reinterpret_cast<void *>(static_cast<uintptr_t>(Encode(ticket)));
        }

        static Ticket DecodeFromPointer(void *value) noexcept
        {
            return Decode(static_cast<uint64>(reinterpret_cast<uintptr_t>(value)));
        }

        // ── 登记 ────────────────────────────────────────────────────────

        /**
         * 登记载荷并给出票据。
         *
         * @return 无效票据表示拒绝：空指针、表已销毁，或**该地址已有所有者**
         *         （一个载荷只能有一个所有者，覆盖即丢所有权）。
         */
        Ticket Adopt(Payload *payload, void *owner) noexcept
        {
            if (!payload || !alive)
                return Ticket();

            MutexLock guard(&lock);

            uint32 existing = 0;

            if (index_of.TryGetValueByKey(KeyOf(payload), existing))
            {
                ++stats.duplicate_adopt_rejected;
                return Ticket();
            }

            uint32 index = 0;

            if (free_slots.GetCount() > 0)
            {
                index = free_slots[free_slots.GetCount() - 1];
                free_slots.DeleteSwap(free_slots.GetCount() - 1);
            }
            else
            {
                index = static_cast<uint32>(entries.GetCount());
                entries.Add(Entry {});
            }

            Entry &entry = entries[static_cast<int>(index)];

            // 复用槽位必须换代：上一代票据从此只能被判为「已销毁」或「陌生」，
            // 绝不会被误认为指向新载荷。
            entry.generation += 1;

            if (entry.generation == 0)
                entry.generation = 1;

            entry.payload = payload;
            entry.owner   = owner;
            entry.state   = EntryState::Owned;

            index_of.Add(KeyOf(payload), index);

            ++stats.adopted;
            RefreshLive();

            Ticket ticket;
            ticket.index      = index;
            ticket.generation = entry.generation;

            return ticket;
        }

        /**
         * 摘除一条登记但不销毁（拥有者回滚：登记后未能交付）。
         * 只有 owner 相符且处于 Owned 才生效 —— 已交给队列的载荷不能凭空收回。
         */
        bool Abandon(const Ticket ticket, void *owner) noexcept
        {
            MutexLock guard(&lock);

            Entry *entry = LiveEntry(ticket);

            if (!entry || entry->owner != owner || entry->state != EntryState::Owned)
                return false;

            ReleaseSlot(*entry, ticket.index);

            ++stats.abandoned;

            return true;
        }

        /// 已登记 ⇒ 迁到 InFlight（交给队列）。返回 false = 查无票据或状态不符。
        bool MarkInFlight(const Ticket ticket) noexcept
        {
            MutexLock guard(&lock);

            Entry *entry = LiveEntry(ticket);

            if (!entry)
                return false;

            if (entry->state == EntryState::InFlight)
                return true;

            if (entry->state != EntryState::Owned)
                return false;

            entry->state = EntryState::InFlight;

            return true;
        }

        /// 交队列失败时的回滚：InFlight ⇒ Owned，所有权回到拥有者，之后可被 Discard。
        bool UnmarkInFlight(const Ticket ticket) noexcept
        {
            MutexLock guard(&lock);

            Entry *entry = LiveEntry(ticket);

            if (!entry || entry->state != EntryState::InFlight)
                return false;

            entry->state = EntryState::Owned;

            return true;
        }

        // ── 查询 ────────────────────────────────────────────────────────

        /// 票据 → 载荷（仅诊断/解析，不改变授权）。
        Payload *Peek(const Ticket ticket) const noexcept
        {
            if (!ticket.IsValid())
                return nullptr;

            MutexLock guard(&lock);

            const Entry *entry = LiveEntry(ticket);

            return entry ? entry->payload : nullptr;
        }

        /// 载荷 → 当前票据（未登记返回无效票据）。
        Ticket Find(Payload *payload) const noexcept
        {
            if (!payload)
                return Ticket();

            MutexLock guard(&lock);

            uint32 index = 0;

            if (!index_of.TryGetValueByKey(KeyOf(payload), index))
                return Ticket();

            const Entry *entry = Slot(index);

            if (!entry || entry->state == EntryState::Free || entry->payload != payload)
                return Ticket();

            Ticket ticket;
            ticket.index      = index;
            ticket.generation = entry->generation;

            return ticket;
        }

        bool Holds(Payload *payload) const noexcept { return Find(payload).IsValid(); }

        EntryState StateOf(const Ticket ticket) const noexcept
        {
            MutexLock guard(&lock);

            const Entry *entry = LiveEntry(ticket);

            return entry ? entry->state : EntryState::Free;
        }

        void *OwnerOf(const Ticket ticket) const noexcept
        {
            MutexLock guard(&lock);

            const Entry *entry = LiveEntry(ticket);

            return entry ? entry->owner : nullptr;
        }

        int64 LiveCount() const noexcept
        {
            MutexLock guard(&lock);

            return static_cast<int64>(index_of.GetCount());
        }

        Stats GetStats() const noexcept
        {
            MutexLock guard(&lock);

            Stats snapshot = stats;
            snapshot.live  = static_cast<uint64>(index_of.GetCount());

            return snapshot;
        }

        // ── 销毁（唯一授权点）────────────────────────────────────────────

        /**
         * 按票据销毁。票据有效 ⇒ 恰好销毁一次；已销毁 ⇒ AlreadyDestroyed；
         * 槽位已复用（代际不符）⇒ 只可能是「已销毁的旧代」或陌生票据，
         * 两种情况都不会碰新载荷一根汗毛。
         */
        ManagedDestroyResult Destroy(const Ticket ticket) noexcept
        {
            Payload *victim = nullptr;

            {
                MutexLock guard(&lock);

                if (!alive)
                    return ManagedDestroyResult::NoOwnership;

                if (!ticket.IsValid())
                {
                    ++stats.unknown;
                    return ManagedDestroyResult::NoOwnership;
                }

                Entry *entry = Slot(ticket.index);

                if (!entry)
                {
                    ++stats.unknown;
                    return ManagedDestroyResult::NoOwnership;
                }

                if (entry->generation != ticket.generation)
                {
                    // 槽位已换代：只能说明这条票据属于过去。
                    if (entry->destroyed_gen == ticket.generation)
                    {
                        ++stats.already_destroyed;
                        return ManagedDestroyResult::AlreadyDestroyed;
                    }

                    ++stats.unknown;
                    return ManagedDestroyResult::NoOwnership;
                }

                if (entry->state == EntryState::Consumed)
                {
                    ++stats.already_destroyed;
                    return ManagedDestroyResult::AlreadyDestroyed;
                }

                if (entry->state == EntryState::Free)
                {
                    ++stats.unknown;
                    return ManagedDestroyResult::NoOwnership;
                }

                victim = entry->payload;

                entry->destroyed_gen = entry->generation;

                ReleaseSlot(*entry, ticket.index);
                entry->state = EntryState::Consumed;

                ++stats.destroyed;
            }

            if (!victim)
                return ManagedDestroyResult::NoOwnership;

            // 真正释放只在这里：交给 HGL 的 RAII 持有者，出作用域即销毁，
            // 且已在锁外完成，载荷析构可安全再登记/销毁其它载荷。
            {
                AutoDelete<Payload> finalized {victim};
            }

            return ManagedDestroyResult::Destroyed;
        }

        /// 按载荷指针销毁（先查到当前票据）。未登记 ⇒ 拒绝且不释放。
        ManagedDestroyResult Destroy(Payload *payload) noexcept
        {
            const Ticket ticket = Find(payload);

            if (!ticket.IsValid())
            {
                MutexLock guard(&lock);
                ++stats.unknown;
                return ManagedDestroyResult::NoOwnership;
            }

            return Destroy(ticket);
        }

        /**
         * 环/容器析构：摘除本所有者名下的登记，**不销毁**载荷。
         *
         * 为什么不顺手销毁：槽表可能还持有这些指针，容器死了而槽表还活着时
         * 释放会让后续解析变成 UAF。fail-closed：宁可留在原地由更上层收回。
         *
         * `include_in_flight` 用于「拥有者彻底消失」的场合：已在队列里的记录
         * 只有本环会泵（队列按来源身份过滤），环没了就再没人能兑现它，因此
         * 一并摘除登记，把地址还给分配器。摘除后队列的迟到回调只会得到
         * 「查无票据」而什么都不做 —— 安全，但那份载荷随队列一起被放弃。
         */
        int AbandonByOwner(void *owner, const bool include_in_flight = false) noexcept
        {
            if (!owner)
                return 0;

            MutexLock guard(&lock);

            if (!alive)
                return 0;

            int dropped = 0;

            for (int i = 0; i < entries.GetCount(); ++i)
            {
                Entry &entry = entries[i];

                if (entry.owner != owner)
                    continue;

                if (entry.state != EntryState::Owned &&
                    !(include_in_flight && entry.state == EntryState::InFlight))
                    continue;

                ReleaseSlot(entry, static_cast<uint32>(i));

                ++dropped;
                ++stats.abandoned;
            }

            return dropped;
        }

        /**
         * 关闭路径（Clear/ReleaseAll）：销毁本所有者仍持有的全部载荷，恰好一次。
         *
         * 只有在「配套槽表同时不再解析这些指针」时才该调用；已在队列里的载荷
         * （InFlight）不在此列 —— 它们必须等完成证明，由票据销毁。
         */
        int DiscardByOwner(void *owner) noexcept
        {
            if (!owner)
                return 0;

            int                     destroyed = 0;
            ValueArray<Ticket>      pending;

            {
                MutexLock guard(&lock);

                if (!alive)
                    return 0;

                for (int i = 0; i < entries.GetCount(); ++i)
                {
                    const Entry &entry = entries[i];

                    if (entry.state != EntryState::Owned || entry.owner != owner)
                        continue;

                    Ticket ticket;
                    ticket.index      = static_cast<uint32>(i);
                    ticket.generation = entry.generation;

                    pending.Add(ticket);
                }
            }

            for (int i = 0; i < pending.GetCount(); ++i)
            {
                if (Destroy(pending[i]) == ManagedDestroyResult::Destroyed)
                    ++destroyed;
            }

            return destroyed;
        }
    };
}//namespace hgl
