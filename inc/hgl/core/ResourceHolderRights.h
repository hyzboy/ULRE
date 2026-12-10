#pragma once

/**
 * ResourceHolderRegistry —— 共享使用者份额（阶段 B02）。
 *
 * 解决的问题：句柄拷贝、`ResourceBorrow` 和依赖租约都不表达「谁还持有一份使用
 * 权益」。当多个消费者共享同一资源时，任一消费者归还都只能归还自己的那一份；
 * 只有最后一份归还后，管理器才可以发起全局退休。仅靠借用计数或句柄拷贝会把
 * 「读一下」与「长期持有」混在一起，也无法防止某一方多归还一次。
 *
 * 本类只登记**权益份额**：
 *   · 不拥有载荷，不析构载荷，不是第二个销毁权威；
 *   · 不登记依赖边（依赖用 `ResourceDependencyGraph`），不保护物理存活
 *     （借用用 `ResourceBorrow`），不证明 GPU 使用（提交证据见 `FrameSubmission`）；
 *   · 最后一份归还在原槽位保留待交接身份；退休仍由管理器执行。
 *
 * 份额对象 `ResourceHolderShare`：
 *   · 不可拷贝、可移动；析构即归还，重复归还报 `AlreadyReleased` 而不重复减计；
 *   · 绑定发行序号，防止同一身份的两份份额互相冒领；
 *   · 注册表先于份额销毁时，归还会因存活信标失效而被拒绝（fail-closed），
 *     不会访问已析构的注册表。
 *
 * 线程契约：与 `ResourceControlStore` 一致，只在拥有者线程调用。本类不加锁，
 * 也不提供跨线程投递；跨线程只允许投递请求，由拥有者线程执行。
 *
 * 因此 `Acquire` / `Release` / `Count` / `HasPendingReturn` 等全部份额操作都必须
 * 归拥有者线程。其他线程若需要「这个身份还能不能发行份额」，应查询
 * `BufferLifecycleBook` 的只读询问（该类内部以 `entries_lock` 串行化），
 * **不得**用本注册表代替——那会读到一块正在被拥有者线程改写的槽表。
 *
 * 容量：在世份额与待交接身份共同占用上限（默认 4096）。达到上限时 `Acquire` 返回 `Capacity`，且
 * 不改变任何计数、不发行序号；不存在「先塞进去再截断」的路径。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/type/Smart.h>`。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceAuthority.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/Smart.h>
#include <hgl/sync/Atomic.h>
#include <hgl/sync/Mutex.h>
#include <hgl/sync/CondVar.h>
#include <hgl/thread/ThreadIdentity.h>
#include <hgl/log/Log.h>

namespace hgl
{
    /// `Acquire` 的结论。
    enum class HolderAcquireStatus : uint8
    {
        Ok = 0,
        InvalidHandle,   ///< 句柄结构无效：未登记任何份额
        Capacity,        ///< 份额已达上限或扩容失败：计数与序号均未改变
        ShareBusy,       ///< 出参份额仍有效：调用方必须先归还或移动走
        RegistryClosed,  ///< 注册表已销毁（只能经残留份额观察到）
        Closing,         ///< 注册表关闭，或最后一份已归还并待管理器接管退休
        WrongThread,     ///< 非拥有者线程：本次调用被拒绝，未做任何改动
    };

    /// 份额归还的结论。
    enum class HolderReleaseStatus : uint8
    {
        Released = 0,      ///< 已归还，该身份仍有其它份额
        ReleasedLast,      ///< 已归还并保留待交接身份：管理器负责申请全局退休
        HandoffDeferred,   ///< 最后一份已归还，但当场交接**被拒**：准入未关闭，
                           ///< 责任以 `pending_return` 完整保留，必须由泵动补交，
                           ///< 不得当成已受理退休
        AlreadyReleased,   ///< 重复归还：计数不变
        StaleShare,        ///< 份额已失效（身份被 Forget/Clear，或注册表已销毁）
        WrongThread,       ///< 非拥有者线程：份额与责任均未改变，必须由拥有者线程重试
        Orphaned,          ///< 非拥有者线程析构：责任已写入发行时预留的交接格子，
                           ///< 等待拥有者收割
    };

    enum class HolderHandoffStatus : uint8
    {
        Accepted = 0,
        AlreadyPending,
        NoPendingReturn,
        WrongDomain,
        AuthorityUnavailable,
        StaleIdentity,
        ContextConflict,
        RejectedCapacity,
        RejectedInvalid,
        RejectedUnavailable,
        RejectedClosing,
    };

    enum class HolderForgetStatus : uint8
    {
        Forgotten = 0,
        InvalidHandle,
        AuthorityUnavailable,
        IdentityAlive,
        WrongThread,          ///< 非拥有者线程：未做任何改动
    };

    struct HolderForgetResult
    {
        HolderForgetStatus status = HolderForgetStatus::InvalidHandle;
        uint32 forgotten_shares = 0;
        bool pending_removed = false;
    };

    inline const char * GetHolderForgetStatusName(const HolderForgetStatus status) noexcept
    {
        switch (status)
        {
            case HolderForgetStatus::Forgotten:            return "Forgotten";
            case HolderForgetStatus::InvalidHandle:        return "InvalidHandle";
            case HolderForgetStatus::AuthorityUnavailable: return "AuthorityUnavailable";
            case HolderForgetStatus::IdentityAlive:         return "IdentityAlive";
            case HolderForgetStatus::WrongThread:           return "WrongThread";
        }
        return "Unknown";
    }

    inline const char * GetHolderAcquireStatusName(const HolderAcquireStatus status) noexcept
    {
        switch (status)
        {
            case HolderAcquireStatus::Ok:             return "Ok";
            case HolderAcquireStatus::InvalidHandle:  return "InvalidHandle";
            case HolderAcquireStatus::Capacity:       return "Capacity";
            case HolderAcquireStatus::ShareBusy:      return "ShareBusy";
            case HolderAcquireStatus::RegistryClosed: return "RegistryClosed";
            case HolderAcquireStatus::Closing:        return "Closing";
            case HolderAcquireStatus::WrongThread:     return "WrongThread";
        }
        return "Unknown";
    }

    inline const char * GetHolderReleaseStatusName(const HolderReleaseStatus status) noexcept
    {
        switch (status)
        {
            case HolderReleaseStatus::Released:        return "Released";
            case HolderReleaseStatus::ReleasedLast:    return "ReleasedLast";
            case HolderReleaseStatus::HandoffDeferred: return "HandoffDeferred";
            case HolderReleaseStatus::AlreadyReleased: return "AlreadyReleased";
            case HolderReleaseStatus::StaleShare:      return "StaleShare";
            case HolderReleaseStatus::WrongThread:     return "WrongThread";
            case HolderReleaseStatus::Orphaned:        return "Orphaned";
        }
        return "Unknown";
    }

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

    /**
     * 越界析构责任的**持久承接者**。
     *
     * 交接邮箱属于注册表 cookie；注册表析构后仍可能有份额在别的线程析构，而
     * cookie 本身也会随最后一个强引用消失。若责任只写在一个即将销毁的邮箱里，
     * 计数会随对象一起蒸发 —— 这正是「封口测试通过、真实析构却丢责」的缺口。
     *
     * 本台账在 cookie 析构时把仍未被拥有者收割的交接格子转入进程级记录：责任
     * 不再依赖任何注册表/设备对象而存续，直到拥有者线程（或进程收尾）显式
     * `DrainFor(owner_id)` / `Drain()` 把它作为「注册表已死、不可能再退休」的
     * 孤儿责任消费。记录带 `owner_id`，避免同 Tag 的多个注册表互相串账。
     *
     * 这不是第二套退休权威：记录只证明「这里还有一份未履行的归还责任」，
     * 不替任何人执行退休。线程安全：内部互斥，任意线程可 Record；Drain 应由
     * 拥有者线程或进程收尾调用。
     */
    template<typename Tag>
    class ResourceHolderOrphanLedger
    {
    public:

        using Handle = ResourceHandle<Tag>;

        /// 台账上限：责任可能永远无法退休，不能让记录无界增长。
        static constexpr int kMaxRecords = 4096;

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
            static ResourceHolderOrphanLedger *ledger = new ResourceHolderOrphanLedger();
            return *ledger;
        }

        void Record(const uint64 owner_id, const Handle handle,
                    const uint64 serial, const uint32 index) noexcept
        {
            hgl::MutexLock guard(&lock);

            // 上限满：责任不能当成已收敛。overflow 让计数继续如实非零，
            // 并记住最后一个溢出者，便于关闭报告归因。
            if (records.GetCount() >= kMaxRecords)
            {
                ++overflow;
                overflow_owner = owner_id;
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
                ++overflow;
                overflow_owner = owner_id;
            }
        }

        /// 尚未被消费的孤儿责任数（含无法分配记录的溢出上界）。
        uint32 PendingCount() const noexcept
        {
            hgl::MutexLock guard(&lock);
            return static_cast<uint32>(records.GetCount()) + overflow;
        }

        /// 某个注册表实例尚未被消费的责任数（溢出只按最后溢出者归因）。
        uint32 PendingCountFor(const uint64 owner_id) const noexcept
        {
            hgl::MutexLock guard(&lock);

            uint32 count = (overflow_owner == owner_id) ? overflow : 0u;

            for (int i = 0; i < records.GetCount(); ++i)
                if (records[i].owner_id == owner_id)
                    ++count;

            return count;
        }

        bool HasOverflow() const noexcept
        {
            hgl::MutexLock guard(&lock);
            return overflow != 0;
        }

        /// 进程收尾显式泵动：消费全部孤儿责任并返回条数。
        uint32 Drain() noexcept
        {
            hgl::MutexLock guard(&lock);

            const uint32 count = static_cast<uint32>(records.GetCount()) + overflow;

            records.Clear();
            overflow = 0;
            overflow_owner = 0;
            return count;
        }

        /**
         * 按注册表实例显式泵动：只消费该 owner 的记录并返回条数。
         *
         * @param out 非空时带回被消费的身份，调用方必须逐条记录（这些身份已
         *            不可能再由该注册表退休）。分配失败时保留台账，返回 0。
         */
        uint32 DrainFor(const uint64 owner_id, ValueArray<OrphanRecord> *out = nullptr) noexcept
        {
            hgl::MutexLock guard(&lock);

            try
            {
                ValueArray<OrphanRecord> keep;
                keep.Reserve(records.GetCount());

                uint32 consumed = 0;

                for (int i = 0; i < records.GetCount(); ++i)
                {
                    const OrphanRecord &rec = records[i];

                    if (rec.owner_id != owner_id)
                    {
                        keep.Add(rec);
                        continue;
                    }

                    if (out)
                        out->Add(rec);

                    ++consumed;
                }

                records.Clear();
                records = keep;

                if (overflow_owner == owner_id)
                {
                    consumed += overflow;
                    overflow = 0;
                    overflow_owner = 0;
                }

                return consumed;
            }
            catch (...)
            {
                // 分配失败不消费任何责任；台账原样保留，下一轮可重试。
                return 0;
            }
        }

    private:

        mutable hgl::Mutex lock;
        ValueArray<OrphanRecord> records;
        uint32 overflow       = 0;
        uint64 overflow_owner = 0;
    };

    /**
     * 注册表存活信标：份额在注册表析构后归还时据此 fail-closed。
     *
     * 交接邮箱也放在这里：份额持强引用即可安全发布，不再在析构路径访问
     * 可能已经销毁的注册表对象。
     *
     * 强引用语义：份额持 `SharedPtr` 到 cookie，因此注册表析构后 cookie 仍
     * 存活到最后一个份额归还；邮格子在此转入 `ResourceHolderOrphanLedger`，
     * 责任不会随注册表一起消失。
     */
    template<typename Tag>
    struct ResourceHolderCookie
    {
        using Handle = ResourceHandle<Tag>;

        /// 一份已发行责任预留的交接格子（按槽位索引一一对应）。
        struct HandoffCell
        {
            Handle handle;
            uint64 serial = 0;
            uint32 index  = 0;
            bool   used   = false;
        };

        atom_bool alive {true};

        /// 本注册表实例的进程单调身份：台账按它归因与按实例消费。
        uint64    owner_id = 0;

        /// 注册表析构已封口：此后只允许把责任写进邮箱，不允许再触碰槽表/发布门。
        atom_bool sealed {false};

        /// 发布/析构封口：注册表析构先封住新发布，再等在飞发布退出。
        mutable hgl::Mutex   gate;
        mutable hgl::CondVar gate_drained;
        atom_bool accepting {true};
        uint32    publishers = 0;      ///< 受 `gate` 保护

        /// 拥有者线程镜像：份额析构可据此判定是否走孤儿交接，无需解引用注册表。
        atom_uint64 owner_thread_id {0};
        atom_bool   owner_thread_guard {false};

        /// 交接邮箱：与槽表同阶，发行时预留；析构路径只写已保留的格子。
        mutable hgl::Mutex     handoff_lock;
        ValueArray<HandoffCell> handoff;
        atom_uint32 orphan_pending {0};
        atom_bool   handoff_invariant_broken {false};

        /// 成功进入发布门的累计次数（诊断/测试：一次析构交接必须只准入一次）。
        atom_uint64 publish_entries {0};

        /// 测试同步点：写交接格子之前调用（生产恒为 nullptr）。
        void (*publish_barrier)(void *) = nullptr;
        void          *publish_barrier_user = nullptr;

        /// 注册失败（邮箱扩容/不变量破坏）时拒绝发行，而不是丢掉责任。
        bool EnsureHandoffCapacity(const int count) noexcept
        {
            hgl::MutexLock guard(&handoff_lock);

            if (handoff.GetCount() >= count)
                return true;

            try
            {
                handoff.Reserve(count);

                while (handoff.GetCount() < count)
                {
                    HandoffCell cell;
                    handoff.Add(cell);
                }
            }
            catch (...)
            {
                handoff_invariant_broken.store(true);
                return false;
            }

            return true;
        }

        /// 复用槽位前清空预留格子；格子仍有未收割责任时拒绝覆盖。
        bool ResetHandoffCell(const uint32 index) noexcept
        {
            hgl::MutexLock guard(&handoff_lock);

            if (index >= static_cast<uint32>(handoff.GetCount()))
                return false;

            if (handoff[static_cast<int>(index)].used)
                return false;

            handoff[static_cast<int>(index)] = HandoffCell();
            return true;
        }

        /// 进入一次注册表访问：封口后拒绝，否则计数并让析构等待。
        bool BeginPublish() noexcept
        {
            hgl::MutexLock guard(&gate);

            if (!accepting.load() || !alive.load())
                return false;

            ++publishers;
            publish_entries.fetch_add(1);
            return true;
        }

        void EndPublish() noexcept
        {
            hgl::MutexLock guard(&gate);

            if (publishers > 0)
                --publishers;

            if (publishers == 0)
                gate_drained.Broadcast();
        }

        /// 注册表析构：封住新发布并等待所有在飞发布退出。
        void SealForDestruction() noexcept
        {
            hgl::MutexLock guard(&gate);

            sealed.store(true);
            accepting.store(false);
            alive.store(false);

            while (publishers != 0)
                gate_drained.Wait(&gate, 1.0);
        }

        /// 发布一条越界析构责任。幂等：同一 serial 重复发布不算新责任。
        bool PublishHandoff(const Handle handle, const uint64 serial, const uint32 index) noexcept
        {
            if (!BeginPublish())
                return false;

            const bool published = PublishHandoffWhilePublished(handle, serial, index);

            EndPublish();
            return published;
        }

        /**
         * 在**已持有发布资格**的前提下发布一条越界析构责任。
         *
         * 析构归还已经先进入发布门（保证注册表不在调用期间析构），随后才判定
         * 是否越界线程。若这里再次 `BeginPublish()`，注册表可能恰在两次准入
         * 之间封口：第二次失败会让调用方清空份额，责任随之丢失。因此复核路径
         * 复用外层资格，只做一次发布事务。
         *
         * @pre 调用方已在同一 cookie 上成功 `BeginPublish()`，且在返回前不释放。
         */
        bool PublishHandoffWhilePublished(const Handle handle, const uint64 serial,
                                          const uint32 index) noexcept
        {
            // 测试同步点：允许在「已持有发布资格、尚未写格子」处暂停，用来验证
            // 注册表封口必须等待这次交接完成（生产恒为 nullptr）。
            if (publish_barrier)
                publish_barrier(publish_barrier_user);

            bool published = false;

            {
                hgl::MutexLock guard(&handoff_lock);

                if (index < static_cast<uint32>(handoff.GetCount()))
                {
                    HandoffCell &cell = handoff[static_cast<int>(index)];

                    if (!cell.used)
                    {
                        cell.handle = handle;
                        cell.serial = serial;
                        cell.index  = index;
                        cell.used   = true;
                        published   = true;
                        orphan_pending.fetch_add(1);
                    }
                    else if (cell.serial == serial && cell.handle == handle)
                    {
                        published = true;   // 重复发布：责任已登记
                    }
                    else
                    {
                        handoff_invariant_broken.store(true);
                    }
                }
                else
                {
                    handoff_invariant_broken.store(true);
                }
            }

            return published;
        }

        /**
         * 封口后的越界析构责任：槽表与发布门都已不可用，直接转入持久台账。
         *
         * 与 `PublishHandoffWhilePublished` 的区别：这里不写邮箱、不计
         * `orphan_pending`，也不再假装还有拥有者线程会来收割 —— 注册表已经
         * 析构，唯一的收敛方式是台账的显式泵动。
         */
        void RecordSealedOrphan(const Handle handle, const uint64 serial,
                                const uint32 index) noexcept
        {
            ResourceHolderOrphanLedger<Tag>::Instance().Record(owner_id, handle, serial, index);
        }

        /**
         * 把仍未被收割的邮箱格子转入持久台账。
         *
         * 注册表析构（封口之后）与 cookie 析构都会调用：前者让责任尽快脱离
         * 已死的注册表，后者作为最后兜底，保证「邮箱随对象销毁」不再等于
         * 「责任消失」。
         */
        void FlushMailboxToLedger() noexcept
        {
            hgl::MutexLock guard(&handoff_lock);

            for (int i = 0; i < handoff.GetCount(); ++i)
            {
                if (!handoff[i].used)
                    continue;

                ResourceHolderOrphanLedger<Tag>::Instance().Record(
                    owner_id, handoff[i].handle, handoff[i].serial, handoff[i].index);

                handoff[i] = HandoffCell();
            }

            orphan_pending.store(0);
        }

        ~ResourceHolderCookie()
        {
            // 最后一个份额可能在本对象之后才析构；那时没有发布门可进，
            // 责任由 `RecordSealedOrphan` 直接写台账，因此这里只处理
            // 封口前已写入、尚未被拥有者收割的格子。
            FlushMailboxToLedger();
        }
    };

    template<typename Tag> class ResourceHolderRegistry;

    /**
     * 一份可独立归还的使用权益。
     *
     * 只应由 `ResourceHolderRegistry::Acquire` 发行。移动是**交换**：被移动对象的
     * 旧份额转交给目标，归还义务不会凭空消失。
     */
    template<typename Tag>
    class ResourceHolderShare
    {
    public:

        using Handle = ResourceHandle<Tag>;

    private:

        ResourceHolderRegistry<Tag> *owner  = nullptr;
        /// 强引用：注册表析构后，邮箱/封口状态必须存活到最后一个份额归还，
        /// 否则晚到的析构只能把责任丢掉（弱引用会让 cookie 随注册表一起死）。
        SharedPtr<ResourceHolderCookie<Tag>> cookie;
        Handle                        handle;
        uint64                        serial = 0;
        uint32                        index  = 0;

        friend class ResourceHolderRegistry<Tag>;

        void ClearFields() noexcept
        {
            owner  = nullptr;
            cookie = SharedPtr<ResourceHolderCookie<Tag>>();
            handle = Handle();
            serial = 0;
            index  = 0;
        }

    public:

        ResourceHolderShare() = default;
        ~ResourceHolderShare() { ReleaseOnDestroy(); }

        ResourceHolderShare(const ResourceHolderShare &) = delete;
        ResourceHolderShare &operator=(const ResourceHolderShare &) = delete;

        ResourceHolderShare(ResourceHolderShare &&other) noexcept
            : owner(other.owner), cookie(other.cookie), handle(other.handle),
              serial(other.serial), index(other.index)
        {
            other.ClearFields();
        }

        ResourceHolderShare &operator=(ResourceHolderShare &&other) noexcept
        {
            if (this == &other)
                return *this;

            // 交换而非覆盖：被移动对象的旧份额转交给源对象，归还义务不丢失。
            ResourceHolderRegistry<Tag> *old_owner = owner;
            const SharedPtr<ResourceHolderCookie<Tag>> old_cookie = cookie;
            const Handle old_handle = handle;
            const uint64 old_serial = serial;
            const uint32 old_index  = index;

            owner  = other.owner;
            cookie = other.cookie;
            handle = other.handle;
            serial = other.serial;
            index  = other.index;

            other.owner  = old_owner;
            other.cookie = old_cookie;
            other.handle = old_handle;
            other.serial = old_serial;
            other.index  = old_index;

            return *this;
        }

        bool IsValid() const noexcept { return owner != nullptr && serial != 0; }

        /// 本份额对应的资源身份；无效份额返回空句柄。
        Handle GetHandle() const noexcept { return IsValid() ? handle : Handle(); }

        /**
         * 归还本份额（幂等）。
         *
         * `ReleasedLast` 表示该身份已保留在注册表的待交接槽中；管理器负责读取并
         * 接管退休，不得在此析构载荷。析构归还也保留同样的记录。
         */
        HolderReleaseStatus Release() noexcept;

    private:

        /// 析构专用：被拒时无法重试，责任交给注册表。
        HolderReleaseStatus ReleaseOnDestroy() noexcept;
    };

    template<typename Tag>
    class ResourceHolderRegistry
    {
    public:

        using Handle = ResourceHandle<Tag>;
        using Share  = ResourceHolderShare<Tag>;

        /// 最后一份归还时的同步交接钩子（true = 已受理退休请求）。
        using LastReturnHook = bool (*)(void *user, Handle handle);

        static constexpr uint32 kDefaultCapacity = 4096;

        struct Stats
        {
            uint32 live_shares        = 0;   ///< 当前在世份额数
            uint32 live_identities    = 0;   ///< 当前仍有份额的资源身份数
            uint32 pending_returns    = 0;   ///< 最后一份归还后待管理器处理的身份数
            uint32 peak_shares        = 0;   ///< 历史在世份额峰值
            uint32 slot_count         = 0;   ///< 份额槽位数（含已归还）
            bool   closing            = false;
            uint64 total_acquired     = 0;
            uint64 total_released     = 0;
            uint64 released_last      = 0;   ///< 归还后该身份无份额的次数
            uint64 rejected_invalid   = 0;
            uint64 rejected_capacity  = 0;
            uint64 rejected_busy      = 0;   ///< 出参份额仍有效
            uint64 rejected_closing   = 0;
            uint64 forgotten          = 0;   ///< 因身份失效被 Forget/Clear 的份额
            uint64 stale_releases     = 0;   ///< 已失效份额的归还尝试
            uint64 already_released   = 0;
            uint64 pending_reaped     = 0;   ///< 因身份已失效被清掉的待交接记录
            uint64 pending_withdrawn  = 0;   ///< 管理器确认「无退休意图」后撤销的待交接占位
            uint64 last_return_handoff_ok       = 0;   ///< 最后归还当场完成准入关闭
            uint64 last_return_handoff_failed   = 0;   ///< 当场交接失败：责任保留，泵动重试
            uint64 last_return_handoff_deferred = 0;   ///< 未装钩子：只能由泵动交接
        };

    private:

        struct Slot
        {
            Handle handle;
            uint64 serial = 0;
            bool   alive  = false;
            bool   pending_return = false;
            bool   handed_off     = false;   ///< 退休簿已受理该待交接身份
        };

        ValueArray<Slot>              slots;
        SharedPtr<ResourceHolderCookie<Tag>> cookie { new ResourceHolderCookie<Tag>() };

        /**
         * 最后一份归还时的同步交接钩子。
         *
         * 返回 true = 退休请求已被受理（身份已进入 Closing），false = 未受理，
         * 责任仍完全留在注册表（`pending_return` 保持），由泵动重试。
         *
         * 与借用归还钩子同理，这是「让机制自己保证」而不是靠调用方记得补一步：
         * 少一次交接就会让已归还的身份在窗口内继续被新依赖者使用。
         */
        LastReturnHook last_return_hook = nullptr;
        void          *last_return_user = nullptr;

        uint32 capacity_limit  = kDefaultCapacity;
        uint64 next_serial     = 0;
        uint32 live_shares     = 0;
        uint32 live_identities = 0;
        uint32 pending_returns = 0;
        uint32 peak_shares     = 0;
        bool closing           = false;

        mutable Stats stats;

        /**
         * 越界析构责任：发行时已在 `cookie` 里预留与槽位索引一一对应的格子。
         *
         * 析构路径只写格子（独立小锁、无分配、不碰槽表），拥有者线程在下一次
         * 公开发行/归还/计数入口收割：按 `serial` 校验后复用正常归还逻辑
         * （含最后一份钩子与 `pending_return`）。容量与在世份额同阶，不存在
         * 「环满清空责任」的路径。
         */
        mutable bool draining_orphans = false;

        /// 责任转交只执行一次（析构与显式封口可能都调用）。
        atom_bool responsibility_transferred{false};
        /// 非拥有者线程执行转交：槽表未读，责任仍留在槽表。
        mutable atom_bool transfer_owner_violation{false};

        /**
         * 拥有者线程守卫（可选启用）。
         *
         * 注册表本身**不加锁**：`slots` 与计数只在拥有者线程读写。守卫用于把这条
         * 契约从注释变成可执行事实——启用后，非拥有者线程的任何槽表访问都会被拒绝
         * 并记入 `foreign_thread_calls`，而不是悄悄产生数据竞争。
         *
         * 为什么是 opt-in：图的外部闭入探针会经 `HasPendingReturnRef` 读取本表
         * （`ResourceRetirementDrain.h:205`），其调用线程由使用方决定。只有在确认
         * 该使用方满足拥有者线程契约后才启用，避免把未审计的路径直接变成拒绝。
         *
         * 拒绝是 fail-closed：不发份额、不归还、不做退休判定，责任原样保留。
         */
        atom<uint64> owner_thread_id{0};
        atom_bool    owner_thread_guard{false};
        mutable atom_uint32 foreign_thread_calls{0};

        bool AdmitOwnerCall(const char *what) const noexcept
        {
            if (!owner_thread_guard.load())
                return true;

            if (owner_thread_id.load() == CurrentThreadID())
                return true;

            const uint32 seen = foreign_thread_calls.fetch_add(1);

            if (seen == 0)
                GLogError(u8"[ResourceHolderRegistry] 非拥有者线程访问份额注册表，已拒绝：%s",
                          what ? what : "unspecified");

            return false;
        }

        friend class ResourceHolderShare<Tag>;

        /// 记录一条非拥有者线程的析构归还：写入发行时预留的格子。
        /// `publish_held` 表示调用方已持有发布资格（析构路径），不得二次准入。
        bool RecordOrphanReturn(const Share &share, const bool publish_held) noexcept
        {
            const bool published = publish_held
                ? cookie->PublishHandoffWhilePublished(share.handle, share.serial, share.index)
                : cookie->PublishHandoff(share.handle, share.serial, share.index);

            if (published)
                return true;

            GLogError(u8"[ResourceHolderRegistry] 越界析构责任无法写入预留交接格子"
                        "（index=%u serial=%llu），拒绝把丢失当成已交接",
                      share.index, (unsigned long long)share.serial);
            return false;
        }

        bool DrainOrphansMutable() noexcept
        {
            draining_orphans = true;

            for (;;)
            {
                typename ResourceHolderCookie<Tag>::HandoffCell item;

                {
                    hgl::MutexLock guard(&cookie->handoff_lock);

                    bool picked = false;

                    for (int i = 0; i < cookie->handoff.GetCount(); ++i)
                    {
                        if (!cookie->handoff[i].used)
                            continue;

                        item = cookie->handoff[i];
                        cookie->handoff[i] = typename ResourceHolderCookie<Tag>::HandoffCell();
                        cookie->orphan_pending.fetch_sub(1);
                        picked = true;
                        break;
                    }

                    if (!picked)
                        break;
                }

                // 复用正常归还：serial 不匹配会判 StaleShare，不会重复减计。
                Share adopted;
                adopted.owner  = this;
                adopted.cookie = cookie;
                adopted.handle = item.handle;
                adopted.serial = item.serial;
                adopted.index  = item.index;

                ReleaseShare(adopted, true);
            }

            draining_orphans = false;
            return true;
        }

        /// 权威证明该身份已不可能再复活（域已关闭，或活着但句柄已失效）。
        static bool IsIdentityProvablyDead(const Handle handle) noexcept
        {
            if (!handle.IsValid() || !handle.IsKindOfTag())
                return false;

            ResourceDomainInfo domain;
            if (!GetResourceDomainRegistry().Query(handle.Domain(), domain))
                return false;

            if (domain.state == ResourceDomainState::Closed)
                return true;

            if (domain.state != ResourceDomainState::Alive)
                return false;

            const SharedPtr<ResourceAuthority> authority =
                GetResourceAuthorityDirectory().Find(handle.Domain());

            return authority && authority->Kind() == handle.GetKind() &&
                   !authority->IsLiveRaw(handle.LowWord(), handle.HighWord());
        }

        /// 标记该身份的待交接责任已被退休簿受理（用于区分“已交接”与“被遗弃”）。
        void MarkPendingHandedOff(const Handle handle) noexcept
        {
            for (int i = 0; i < slots.GetCount(); ++i)
            {
                if (slots[i].pending_return && slots[i].handle == handle)
                {
                    slots[i].handed_off = true;
                    return;
                }
            }
        }

        /// 该身份当前在世份额数（只在拥有者线程调用）。
        uint32 CountUnlocked(const Handle handle) const noexcept
        {
            if (!handle.IsValid())
                return 0;

            uint32 count = 0;

            for (int i = 0; i < slots.GetCount(); ++i)
            {
                const Slot &slot = slots[i];

                if (slot.alive && slot.handle == handle)
                    ++count;
            }

            return count;
        }

        HolderReleaseStatus ReleaseShare(Share &share) noexcept
        {
            return ReleaseShare(share, false, false);
        }

        /// 析构归还：调用方没有重试机会，责任必须由注册表保留。
        /// `publish_held` 恒为 true：份额析构已先进入发布门。
        HolderReleaseStatus ReleaseShareOnDestroy(Share &share) noexcept
        {
            return ReleaseShare(share, true, true);
        }

    private:

        /**
         * 归还一份份额。
         *
         * `destroying` 区分两种来源：
         *   · 显式归还被钩子拒绝 ⇒ **保留份额与唯一预留**，调用方可原地重试；
         *   · 析构归还被拒 ⇒ 调用方已无法重试，只能清除份额并把责任留给泵动。
         *
         * 首次进入「最后一份」时建立 `pending_return` 预留；重试复用同一份预留，
         * 不得重复累加（否则容量与快照都会被虚增）。
         */
        HolderReleaseStatus ReleaseShare(Share &share, const bool destroying,
                                         const bool publish_held = false) noexcept
        {
            if (!AdmitOwnerCall("ReleaseShare"))
            {
                if (!destroying)
                    return HolderReleaseStatus::WrongThread;

                // 析构没有重试机会：对象即将消失，责任必须留在能被拥有者收回之处。
                // 只改交接邮箱（独立小锁），不碰槽表，避免在非拥有者线程产生竞争。
                // `publish_held` 时复用外层发布资格，避免二次准入在封口处失败。
                const bool recorded = RecordOrphanReturn(share, publish_held);

                share.ClearFields();

                return recorded ? HolderReleaseStatus::Orphaned
                                : HolderReleaseStatus::WrongThread;
            }

            // 拥有者线程：先收割越界析构留下的责任，再处理本次归还。
            DrainOrphans();

            if (!share.IsValid())
                return HolderReleaseStatus::AlreadyReleased;

            // 注册表先于份额销毁：不得访问已析构对象。
            SharedPtr<ResourceHolderCookie<Tag>> alive = share.cookie;

            if (!alive || !alive->alive.load() || share.owner != this)
            {
                ++stats.stale_releases;
                share.ClearFields();
                return HolderReleaseStatus::StaleShare;
            }

            if (share.index >= static_cast<uint32>(slots.GetCount()))
            {
                ++stats.stale_releases;
                share.ClearFields();
                return HolderReleaseStatus::StaleShare;
            }

            Slot &slot = slots[static_cast<int>(share.index)];

            if (!slot.alive || slot.serial != share.serial || !(slot.handle == share.handle))
            {
                ++stats.stale_releases;
                share.ClearFields();
                return HolderReleaseStatus::StaleShare;
            }

            const uint32 remaining = CountUnlocked(share.handle);
            const bool   is_last   = remaining <= 1;

            // 当场交接是否真的被受理：只有受理才算「归还与准入关闭同一边界」。
            bool handoff_accepted = false;

            // 先关闭「新份额」准入，再清除份额本身：`Acquire` 一旦看到 pending
            // 就拒绝，所以不会有人在交接期间拿到新份额、随后拿它登记依赖。
            // 已经持有份额的消费者仍可继续工作并在之后归还 —— 这是契约允许的。
            //
            // 钩子必须在份额计数归零**之前**调用：它进入图边界把准入关闭，
            // 于是「份额归零」与「不再接受新依赖」之间不存在先后窗口。
            if (is_last)
            {
                // 预留只在首次「最后一份」时建立；被拒后的重试复用同一份预留。
                const bool first_reservation = !slot.pending_return;

                if (first_reservation)
                {
                    slot.pending_return = true;
                    slot.handed_off     = false;
                    ++pending_returns;
                }

                // 析构归还时预留已经存在 ⇒ 责任已由注册表承担，不再重复触发钩子
                // （重复触发只会让「被拒次数」虚增，并不能推进任何状态）。
                if (last_return_hook && (!destroying || first_reservation))
                {
                    if (last_return_hook(last_return_user, slot.handle))
                    {
                        handoff_accepted = true;
                        ++stats.last_return_handoff_ok;
                    }
                    else
                    {
                        ++stats.last_return_handoff_failed;

                        // 显式归还被拒：份额与预留都保留，调用方可以原地重试。
                        // 此时不得清除份额，也不得假装已经归还。
                        if (!destroying)
                            return HolderReleaseStatus::HandoffDeferred;
                    }
                }
                else if (!last_return_hook)
                {
                    ++stats.last_return_handoff_deferred;
                }
            }

            slot.alive = false;
            if (live_shares > 0)
                --live_shares;

            if (live_identities > 0 && is_last)
                --live_identities;

            ++stats.total_released;

            share.ClearFields();

            if (is_last)
            {
                ++stats.released_last;

                // 装了钩子却被拒 ⇒ 这不是「已受理退休」，必须让调用方看见差异：
                // 准入未关闭，责任以 `pending_return` 完整保留，等泵动补交。
                // 未装钩子 ⇒ 责任按契约交给注册表（`pending_return`）承接，
                // 与旧语义一致，返回 ReleasedLast。
                if (last_return_hook && !handoff_accepted)
                    return HolderReleaseStatus::HandoffDeferred;

                return HolderReleaseStatus::ReleasedLast;
            }

            return HolderReleaseStatus::Released;
        }

    public:

        ResourceHolderRegistry()
        {
            cookie->owner_id = NextHolderOwnerID();
        }

        ~ResourceHolderRegistry()
        {
            SealAndTransferResponsibility();
        }

        /**
         * 关闭本注册表的登记能力，并把仍存在的责任转入持久台账（幂等）。
         *
         * 析构自动调用；需要「先封口、再按 owner 消费」的宿主（例如图形上下文
         * 关闭成功路径）也可以显式调用。封口后晚到的份额归还/析构会直接写台账，
         * 不再访问槽表。
         */
        void SealAndTransferResponsibility() noexcept
        {
            if (responsibility_transferred.exchange(true))
                return;

            // 遗留份额由调用方负责归还；注册表只是收回自己的登记能力。
            // 先封住新发布并等待在飞发布退出，再让 cookie 失效：份额析构若已经
            // 进入发布临界区，它会先把责任写进 cookie 邮箱后才放行析构；晚到的
            // 归还会因 accepting/alive 失效而 fail-closed，不会访问已析构对象。
            cookie->SealForDestruction();

            // 封口后残留的邮箱责任已不可能再由本注册表收割：转入持久台账，
            // 由拥有者线程/进程收尾显式消费。绝不把「随注册表一起消失」当作收敛。
            cookie->FlushMailboxToLedger();

            // 非拥有者线程不能安全读槽表：责任仍在槽表里，只置可诊断标志，
            // 不伪造「已遗弃」。
            if (!AdmitOwnerCall("SealAndTransferResponsibility"))
            {
                transfer_owner_violation.store(true);
                return;
            }

            // 已归还但仍是 pending_return、且从未成功交给退休簿的身份：没有任何
            // 在世份额会再回调归还，若不留存，责任会随注册表一起消失。已交接的
            // 槽位由退休簿承接；仍在世的份额会由自己的析构路径直接写台账。
            for (int i = 0; i < slots.GetCount(); ++i)
            {
                const Slot &slot = slots[i];

                if (slot.pending_return && !slot.alive && !slot.handed_off)
                    cookie->RecordSealedOrphan(slot.handle, slot.serial, static_cast<uint32>(i));
            }
        }

        /// 本注册表实例的台账归因身份。
        uint64 OwnerID() const noexcept { return cookie->owner_id; }

        /// 注册表析构/转交发生在非拥有者线程（责任仍在槽表，未伪造遗弃）。
        bool TransferOwnerViolation() const noexcept { return transfer_owner_violation.load(); }

        ResourceHolderRegistry(const ResourceHolderRegistry &) = delete;
        ResourceHolderRegistry &operator=(const ResourceHolderRegistry &) = delete;

        /**
         * 启用拥有者线程守卫：记录**调用本方法时**的线程为唯一合法线程。
         *
         * 必须在拥有者线程上、且在任何份额发行之前调用。重复调用保持首次记录的
         * 线程不变（返回 false 表示当前线程不是已记录的拥有者线程）。
         *
         * `cookie` 镜像同一线程身份：份额析构据此判定是否走孤儿交接，从而不必
         * 解引用可能已销毁的注册表。
         */
        bool EnableOwnerThreadGuard() noexcept
        {
            const uint64 current = CurrentThreadID();
            uint64 expected = 0;

            if (!owner_thread_id.compare_exchange_strong(expected, current))
                return expected == current;

            owner_thread_guard.store(true);
            cookie->owner_thread_id.store(current);
            cookie->owner_thread_guard.store(true);
            return true;
        }

        bool IsOwnerThreadGuardEnabled() const noexcept { return owner_thread_guard.load(); }
        uint32 ForeignThreadCallCount() const noexcept { return foreign_thread_calls.load(); }

        /// 待收割的越界析构归还数（诊断）。
        uint32 OrphanPendingCount() const noexcept { return cookie->orphan_pending.load(); }

        /// 交接邮箱不变量是否被破坏（正常路径恒为 false；出现即 fail-closed）。
        bool HasOrphanOverflow() const noexcept { return cookie->handoff_invariant_broken.load(); }

        /// 成功进入发布门的累计次数（诊断/测试：一次析构交接必须只准入一次）。
        uint64 PublishEntryCount() const noexcept { return cookie->publish_entries.load(); }

        /** 测试同步点：写交接格子之前暂停（生产必须保持 nullptr）。 */
        void SetPublishBarrierForTesting(void (*fn)(void *), void *user) noexcept
        {
            cookie->publish_barrier      = fn;
            cookie->publish_barrier_user = user;
        }

        /**
         * 模拟注册表析构封口（测试用）。
         *
         * 封口后不再接受新的发布/发行，但**已进入发布门**的析构交接必须仍能把
         * 责任写进预留格子 —— 这正是封口竞态的判别点。
         */
        void SealForTesting() noexcept
        {
            cookie->SealForDestruction();
        }

        /**
         * 显式收割跨线程析构留下的责任（**只能在拥有者线程**）。
         *
         * 为什么不再是查询的隐式副作用：`const` 查询代表「读」，让它经
         * `const_cast` 改写槽表/计数，既违反 const 契约，也让「谁负责收敛」
         * 无从审计。需要收敛的调用方必须在拥有者线程显式泵动：
         *   · 帧边界/关闭泵（`BufferManager::PumpBufferRetirement`）；
         *   · 退休推进会（`ResourceRetirementDrain::Pump`）；
         *   · `Acquire` / `Release` / `WithdrawPendingReturn` 等可变入口。
         *
         * 未泵动时，只读查询对「可能有未收割责任」一律给保守结果。
         *
         * @return true = 至少处理了一轮（可能没有条目）；false = 无待收割项、
         *         重入或调用线程不是拥有者。
         */
        bool DrainOrphans() noexcept
        {
            if (draining_orphans)
                return false;

            if (cookie->orphan_pending.load() == 0)
                return false;

            if (!AdmitOwnerCall("DrainOrphans"))
                return false;

            return DrainOrphansMutable();
        }

        /**
         * 为同一身份发行一份新份额。
         *
         * 失败时 `out_share` 保持原状，份额计数、身份计数与发行序号都不会改变。
         */
        HolderAcquireStatus Acquire(const Handle handle, Share &out_share)
        {
            if (!AdmitOwnerCall("Acquire"))
                return HolderAcquireStatus::WrongThread;

            DrainOrphans();

            if (out_share.IsValid())
            {
                ++stats.rejected_busy;
                return HolderAcquireStatus::ShareBusy;
            }

            if (!handle.IsValid())
            {
                ++stats.rejected_invalid;
                return HolderAcquireStatus::InvalidHandle;
            }

            if (!cookie->alive.load())
                return HolderAcquireStatus::RegistryClosed;

            if (closing || HasPendingReturn(handle))
            {
                ++stats.rejected_closing;
                return HolderAcquireStatus::Closing;
            }

            if (live_shares + pending_returns >= capacity_limit)
            {
                ++stats.rejected_capacity;
                return HolderAcquireStatus::Capacity;
            }

            // 复用已归还的槽位；没有空闲槽才扩容，且扩容发生在任何状态变更之前。
            int index = -1;

            for (int i = 0; i < slots.GetCount(); ++i)
            {
                if (!slots[i].alive && !slots[i].pending_return)
                {
                    index = i;
                    break;
                }
            }

            if (index < 0)
            {
                const int count = slots.GetCount();

                try
                {
                    slots.Reserve(count + 1);
                }
                catch (...)
                {
                    ++stats.rejected_capacity;
                    return HolderAcquireStatus::Capacity;
                }

                Slot fresh;
                fresh.handle = handle;

                try
                {
                    slots.Add(fresh);
                }
                catch (...)
                {
                    ++stats.rejected_capacity;
                    return HolderAcquireStatus::Capacity;
                }

                index = count;
            }

            // 交接格子与槽位一一对应：先预留，再发布份额。邮箱扩容失败 ⇒ 拒绝发行
            // （不能发行一份将来无法交接的责任）。
            if (!cookie->EnsureHandoffCapacity(index + 1)
               || !cookie->ResetHandoffCell(static_cast<uint32>(index)))
            {
                ++stats.rejected_capacity;
                return HolderAcquireStatus::Capacity;
            }

            // 序号用尽时冻结，不重用旧序号：旧份额可能仍在世。
            if (next_serial == UINT64_MAX)
            {
                ++stats.rejected_capacity;
                return HolderAcquireStatus::Capacity;
            }

            const uint64 serial = ++next_serial;

            Slot &slot = slots[index];

            slot.handle = handle;
            slot.serial = serial;
            slot.alive  = true;
            slot.pending_return = false;
            slot.handed_off     = false;

            ++live_shares;

            if (CountUnlocked(handle) == 1)
                ++live_identities;

            if (live_shares > peak_shares)
                peak_shares = live_shares;

            ++stats.total_acquired;

            out_share.owner  = this;
            out_share.cookie = cookie;
            out_share.handle = handle;
            out_share.serial = serial;
            out_share.index  = static_cast<uint32>(index);

            return HolderAcquireStatus::Ok;
        }

        /// 该身份当前在世份额数。非拥有者线程返回「保守值」并拒绝操作。
        uint32 Count(const Handle handle) const noexcept
        {
            if (!AdmitOwnerCall("Count"))
                return UINT32_MAX;   // 保守：让退休判定认为仍有份额，而不是误判为零

            // 只读查询不隐式收割：还有未收割的跨线程析构责任 ⇒ 任何
            // 「份额已归零」的结论都不成立，必须由拥有者显式 DrainOrphans()。
            if (HasOrphanOverflow() || cookie->orphan_pending.load() != 0)
                return UINT32_MAX;

            return CountUnlocked(handle);
        }

        bool HasAny(const Handle handle) const noexcept
        {
            if (!AdmitOwnerCall("HasAny"))
                return true;

            if (HasOrphanOverflow() || cookie->orphan_pending.load() != 0)
                return true;

            return CountUnlocked(handle) != 0;
        }

        uint32 LiveShareCount() const noexcept
        {
            if (!AdmitOwnerCall("LiveShareCount"))
                return UINT32_MAX;

            // 未收割的越界析构责任仍算「在世」：保守返回不可判定值。
            if (HasOrphanOverflow() || cookie->orphan_pending.load() != 0)
                return UINT32_MAX;

            return live_shares;
        }

        /**
         * 安装「最后一份归还」的同步交接钩子。
         *
         * 装上之后，最后一次归还会在**同一个调用里**把退休请求交给退休簿（受理
         * 即关闭图准入），从而消除「已归还但还能被新依赖者登记」的窗口。
         * 钩子返回 false 时责任仍完整留在注册表，泵动会重试；不允许把失败当成完成。
         *
         * 与借用归还钩子相同，只在拥有者线程安装与调用。
         */
        void SetLastReturnHook(LastReturnHook hook, void *user) noexcept
        {
            if (!AdmitOwnerCall("SetLastReturnHook"))
                return;

            last_return_hook = hook;
            last_return_user = user;
        }

        bool HasPendingReturn(const Handle handle) const noexcept
        {
            if (!AdmitOwnerCall("HasPendingReturn"))
                return true;   // 保守：当作仍有待交接，拒绝新份额

            if (HasOrphanOverflow() || cookie->orphan_pending.load() != 0)
                return true;

            for (int i = 0; i < slots.GetCount(); ++i)
                if (slots[i].pending_return && slots[i].handle == handle)
                    return true;
            return false;
        }

        /**
         * 撤销一个「没有退休意图」的待交接占位。
         *
         * 最后一份份额归还只应让**已有受理退休请求**的身份进入退休；其余身份
         * 仍要允许后续再次发行份额。但归还本身会派生 `pending_return` 占位，
         * 而 `Acquire` 看到占位就拒绝 —— 若不撤销，一个仍存活、可复用的缓冲会
         * 永久无法再取得份额。
         *
         * 调用方必须先经管理侧权威确认该身份**没有**已受理的退休请求；同一
         * 拥有者线程内调用，不存在与 `Request` 的并发窗口。已有退休请求时撤销
         * 会丢责任，因此本方法只清除占位，不改变任何在世份额。
         *
         * @return true = 确实撤销了一条占位
         */
        bool WithdrawPendingReturn(const Handle handle) noexcept
        {
            if (!AdmitOwnerCall("WithdrawPendingReturn"))
                return false;

            DrainOrphans();

            if (!handle.IsValid())
                return false;

            for (int i = 0; i < slots.GetCount(); ++i)
            {
                Slot &slot = slots[i];

                if (!slot.pending_return || !(slot.handle == handle))
                    continue;

                slot.pending_return = false;
                slot.handed_off     = false;

                if (pending_returns > 0)
                    --pending_returns;

                ++stats.pending_withdrawn;
                return true;
            }

            return false;
        }

        /// 该身份当前是否有待交接预留（供依赖图的外部闭入探针只读查询）。
        bool HasPendingReturnRef(const ResourceRef &ref) const noexcept
        {
            // 探针可能需要跨线程读取；未启用守卫时必须由使用方保证线程契约，
            // 启用后一律按「仍有待交接」保守作答，避免拒绝新依赖边。
            if (!AdmitOwnerCall("HasPendingReturnRef"))
                return true;

            // 未收割的越界析构责任可能就是该身份的最后一份：按「仍有待交接」保守作答，
            // 否则依赖图会把新依赖边接到一个已归还的身份上。
            if (HasOrphanOverflow() || cookie->orphan_pending.load() != 0)
                return true;

            if (!ref.IsValid())
                return false;

            for (int i = 0; i < slots.GetCount(); ++i)
            {
                const Slot &slot = slots[i];

                if (!slot.pending_return)
                    continue;

                if (slot.handle.HighWord() == ref.high && slot.handle.LowWord() == ref.low)
                    return true;
            }

            return false;
        }

        uint32 PendingReturnCount() const noexcept
        {
            if (!AdmitOwnerCall("PendingReturnCount"))
                return UINT32_MAX;

            // 每格未收割责任最多产出一条 `pending_return`，因此「已生效 + 待收割」
            // 是上界；泵动收完之后即为精确值。不能返回 UINT32_MAX：那会让收集
            // 端的 Reserve 直接失败，把可收敛的情况误报成无法收敛。
            return pending_returns + cookie->orphan_pending.load();
        }

        /**
         * 遍历当前待交接身份。
         *
         * 访问器允许抛出（例如调用方在收集副本时分配失败）。早先标成 `noexcept`
         * 会让这种分配失败直接 terminate 进程；责任本可保留到下一轮，不该如此。
         */
        template<typename Visitor>
        void VisitPendingReturns(Visitor &&fn)
        {
            if (!AdmitOwnerCall("VisitPendingReturns"))
                return;

            for (int i = 0; i < slots.GetCount(); ++i)
                if (slots[i].pending_return)
                    fn(slots[i].handle);
        }

        /**
         * 向管理器的退休簿交接；待交接记录在身份实际失效前继续保留，以阻止新份额。
         * 退休簿必须已绑定到管理器的 expected_domain。
         */
        HolderHandoffStatus HandoffPendingReturn(const Handle handle,
                                                 const uint64 expected_domain,
                                                 ResourceRetireBook<Tag> &book,
                                                 void *user = nullptr)
        {
            if (!AdmitOwnerCall("HandoffPendingReturn"))
                return HolderHandoffStatus::RejectedUnavailable;

            if (!HasPendingReturn(handle))
                return HolderHandoffStatus::NoPendingReturn;

            if (expected_domain == 0 || handle.Domain() != expected_domain ||
                book.BoundDomain() != expected_domain)
                return HolderHandoffStatus::WrongDomain;

            SharedPtr<ResourceAuthority> authority = GetResourceAuthorityDirectory().Find(expected_domain);
            if (!authority)
                return HolderHandoffStatus::AuthorityUnavailable;

            if (authority->Kind() != handle.GetKind() ||
                !authority->IsLiveRaw(handle.LowWord(), handle.HighWord()))
                return HolderHandoffStatus::StaleIdentity;

            switch (book.Request(handle, user))
            {
                case RetireAcceptStatus::Accepted:
                    MarkPendingHandedOff(handle);
                    return HolderHandoffStatus::Accepted;

                case RetireAcceptStatus::AlreadyPending:
                    if (!book.PendingContextMatches(handle, user))
                        return HolderHandoffStatus::ContextConflict;

                    MarkPendingHandedOff(handle);
                    return HolderHandoffStatus::AlreadyPending;

                case RetireAcceptStatus::RejectedCapacity: return HolderHandoffStatus::RejectedCapacity;
                case RetireAcceptStatus::RejectedInvalid:  return HolderHandoffStatus::RejectedInvalid;
                case RetireAcceptStatus::RejectedUnavailable: return HolderHandoffStatus::RejectedUnavailable;
                case RetireAcceptStatus::RejectedStale: return HolderHandoffStatus::StaleIdentity;
                case RetireAcceptStatus::RejectedClosing: return HolderHandoffStatus::RejectedClosing;
            }
            return HolderHandoffStatus::RejectedInvalid;
        }

        /**
         * 身份已失效（退休/关闭/设备换代）：作废该身份的全部份额及待交接记录。
         * 管理器不得在仍需本表承担退休责任时调用本方法。
         *
         * 仍持有份额的对象在归还时得到 `StaleShare`，不会把新代际的份额减掉。
         * 无法证明身份失效时保留全部份额与待交接记录。
         */
        HolderForgetResult Forget(const Handle handle) noexcept
        {
            HolderForgetResult result;
            if (!AdmitOwnerCall("Forget"))
            {
                result.status = HolderForgetStatus::WrongThread;
                return result;
            }

            if (!handle.IsValid() || !handle.IsKindOfTag())
                return result;

            ResourceDomainInfo domain;
            if (!GetResourceDomainRegistry().Query(handle.Domain(), domain))
            {
                result.status = HolderForgetStatus::AuthorityUnavailable;
                return result;
            }
            if (domain.kind != handle.GetKind())
                return result;
            if (domain.state != ResourceDomainState::Closed)
            {
                if (domain.state != ResourceDomainState::Alive)
                {
                    result.status = HolderForgetStatus::AuthorityUnavailable;
                    return result;
                }
                const SharedPtr<ResourceAuthority> authority =
                    GetResourceAuthorityDirectory().Find(handle.Domain());
                if (!authority || authority->Kind() != handle.GetKind())
                {
                    result.status = HolderForgetStatus::AuthorityUnavailable;
                    return result;
                }
                if (authority->IsLiveRaw(handle.LowWord(), handle.HighWord()))
                {
                    result.status = HolderForgetStatus::IdentityAlive;
                    return result;
                }
            }

            for (int i = 0; i < slots.GetCount(); ++i)
            {
                Slot &slot = slots[i];

                if (slot.pending_return && slot.handle == handle)
                {
                    slot.pending_return = false;
                    slot.handed_off     = false;
                    --pending_returns;
                    result.pending_removed = true;
                }

                if (!slot.alive || !(slot.handle == handle))
                    continue;

                slot.alive = false;
                ++result.forgotten_shares;

                if (live_shares > 0)
                    --live_shares;
            }

            if (result.forgotten_shares != 0)
            {
                stats.forgotten += result.forgotten_shares;

                if (live_identities > 0)
                    --live_identities;
            }

            result.status = HolderForgetStatus::Forgotten;
            return result;
        }

        /// 关闭新份额准入，返回仍在世的份额数；既有份额和待交接责任均保留。
        uint32 BeginClose() noexcept
        {
            if (!AdmitOwnerCall("BeginClose"))
                return UINT32_MAX;

            closing = true;
            return live_shares;
        }

        /// 兼容入口；与 BeginClose 一样，不作废在世份额。
        uint32 Clear() noexcept { return BeginClose(); }

        /**
         * 清掉「身份已被权威证明失效」的待交接记录。
         *
         * 待交接记录占用容量；身份已死（退休已完成、域已关闭、槽位换代）时没有
         * 任何后续责任可履行。管理器泵动时应调用本方法，避免长时间运行后容量被
         * 历史记录耗尽。仍存活或无法判定的记录一律保留（fail-closed）。
         *
         * @return 被清掉的记录数
         */
        uint32 ReapStalePendingReturns() noexcept
        {
            if (!AdmitOwnerCall("ReapStalePendingReturns"))
                return 0;

            // 先收割，否则「跨线程析构留下的最后一份」永远进不了待交接表，
            // 清理逻辑也就看不到它。这是显式泵动入口之一。
            DrainOrphans();

            uint32 removed = 0;

            for (int i = 0; i < slots.GetCount(); ++i)
            {
                Slot &slot = slots[i];

                if (!slot.pending_return || !IsIdentityProvablyDead(slot.handle))
                    continue;

                slot.pending_return = false;
                slot.handed_off     = false;
                --pending_returns;
                ++removed;
            }

            stats.pending_reaped += removed;
            return removed;
        }

        /// 诊断用无租约身份列举（只读，仅拥有者线程）。
        template<typename Visitor>
        void Visit(Visitor &&fn) const noexcept
        {
            for (int i = 0; i < slots.GetCount(); ++i)
            {
                const Slot &slot = slots[i];

                if (slot.alive)
                    fn(slot.handle, slot.serial);
            }
        }

        Stats GetStats() const noexcept
        {
            // 诊断快照：非拥有者线程读它同样会与写者竞争，因此直接拒绝（返回空快照）。
            if (!AdmitOwnerCall("GetStats"))
                return Stats{};

            Stats snapshot = stats;
            snapshot.live_shares     = live_shares;
            snapshot.live_identities = live_identities;
            snapshot.pending_returns = pending_returns;
            snapshot.peak_shares     = peak_shares;
            snapshot.slot_count      = static_cast<uint32>(slots.GetCount());
            snapshot.closing         = closing;
            return snapshot;
        }

        /// 测试/资源上限：只能收缩或扩大份额上限，不影响已有份额。
        bool SetCapacityLimitForTesting(const uint32 limit) noexcept
        {
            if (limit < live_shares + pending_returns)
                return false;

            capacity_limit = limit;
            return true;
        }

        uint32 CapacityLimit() const noexcept { return capacity_limit; }
    };//class ResourceHolderRegistry

    template<typename Tag>
    inline HolderReleaseStatus ResourceHolderShare<Tag>::Release() noexcept
    {
        if (!IsValid())
            return HolderReleaseStatus::AlreadyReleased;

        // 先查存活信标，绝不能先解引用 owner：注册表可能已析构。
        SharedPtr<ResourceHolderCookie<Tag>> alive = cookie;

        if (!alive)
        {
            ClearFields();
            return HolderReleaseStatus::StaleShare;
        }

        // 非拥有者线程的显式归还在注册表内被拒绝并计数；这里先进入发布临界区，
        // 保证注册表在调用期间不会被析构（析构会等待在飞发布退出）。
        if (!alive->alive.load() || !alive->BeginPublish())
        {
            // 注册表已封口/析构：显式归还也无法再进槽表。责任转入持久台账，
            // 而不是随 cookie 一起消失；返回值仍按 fail-closed 语义报告。
            alive->RecordSealedOrphan(handle, serial, index);
            ClearFields();
            return HolderReleaseStatus::StaleShare;
        }

        ResourceHolderRegistry<Tag> *const registry = owner;

        // 显式归还：被拒时注册表会保留本份额，调用方可原地重试。
        const HolderReleaseStatus status = registry->ReleaseShare(*this);

        alive->EndPublish();
        return status;
    }

    template<typename Tag>
    inline HolderReleaseStatus ResourceHolderShare<Tag>::ReleaseOnDestroy() noexcept
    {
        if (!IsValid())
            return HolderReleaseStatus::AlreadyReleased;

        SharedPtr<ResourceHolderCookie<Tag>> alive = cookie;

        if (!alive)
        {
            ClearFields();
            return HolderReleaseStatus::StaleShare;
        }

        // 析构没有重试机会：责任只能留给注册表，由泵动接管；注册表已封口时
        // 则直接转入持久台账 —— 两种去向都不允许「责任随对象消失」。
        // 发布临界区同时承担两件事：注册表寿命（析构等待在飞发布）与越界
        // 析构责任（注册表把内容写进发行时预留的交接格子）。
        if (!alive->alive.load() || !alive->BeginPublish())
        {
            alive->RecordSealedOrphan(handle, serial, index);
            ClearFields();
            return HolderReleaseStatus::Orphaned;
        }

        ResourceHolderRegistry<Tag> *const registry = owner;

        const HolderReleaseStatus status = registry->ReleaseShareOnDestroy(*this);

        alive->EndPublish();
        return status;
    }
}//namespace hgl
