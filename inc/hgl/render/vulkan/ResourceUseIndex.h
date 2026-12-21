#pragma once

/**
 * ResourceUseIndex —— 按**资源本体身份**聚合在飞用途的索引（C03 证据门）。
 *
 * 解决的问题：用途证据原本只存在于各条命令单元的 `ResourceUseSet` 里，
 * 退休侧无法回答「这份本体现在还有没有被别的命令单元/队列用着」。只拿一次
 * 提交凭据当完成证明，会把「另一个队列仍在读」「本次录制尚未提交」误判成
 * 可以回收。
 *
 * 本类**不是第二套证据权威**，只是索引：
 *   · 登记项只保存 `ResourceUseSet*` 与槽代际，不复制 token、不推进状态；
 *   · `Query()` 把状态判定原样交给各集合（`QueryUseEvidence`），多集合汇合时
 *     取最保守结论；
 *   · 集合释放用途/重置/丢弃时由集合自己注销，索引不替它释放任何用途。
 *
 * 结论语义：
 *   Unindexed  该身份没有被本索引覆盖（未接线路径）⇒ 调用方必须保守等待
 *   Empty      覆盖完整且当前没有任何登记用途 ⇒ 可以视为无在飞工作
 *   Pending    仍有登记用途：录制未提交、提交未证明完成、仍可能再次提交，
 *              或用途槽仍由所有者持有（未 reset/discard 没收）
 *   Complete   保留：本次收紧后，仍持有用途一律判 Pending；只有所有者完成
 *              reset/discard（用途槽消失）才会得到 Empty。该值不再由受限用途
 *              路径产生，读侧仍按「可退休」兼容处理
 *   Unknown    状态不可判定（冻结/隔离/查询快照引用分配失败/漏账）⇒ 保留资源
 *
 * 线程契约：与 `ResourceUseSet` 一致——集合侧在持有自身 `state_lock` 时登记；
 * 查询侧**先释放索引锁再询问集合**，因此锁序恒为「集合锁 → 索引锁」，不存在
 * 反向嵌套。跨线程只做只读查询。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/sync/Mutex.h>`。
 */

#include <hgl/render/vulkan/ResourceIdentity.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/sync/Mutex.h>
#include <hgl/sync/CondVar.h>
#include <hgl/sync/Atomic.h>
#include <hgl/time/Time.h>
#include <hgl/util/hash/FNV1a.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class ResourceUseSet;
    class ResourceUseIndexAccess;
    class ResourceUseIndexControl;

    /// 单个身份的证据汇合结论。`Unindexed` 与 `Empty` 必须严格区分。
    enum class UseIndexVerdict : uint8
    {
        Unindexed = 0,
        Empty,
        Pending,
        Complete,
        Unknown,
    };

    inline const char * GetUseIndexVerdictName(const UseIndexVerdict verdict) noexcept
    {
        switch (verdict)
        {
            case UseIndexVerdict::Unindexed: return "Unindexed";
            case UseIndexVerdict::Empty:     return "Empty";
            case UseIndexVerdict::Pending:   return "Pending";
            case UseIndexVerdict::Complete:  return "Complete";
            case UseIndexVerdict::Unknown:   return "Unknown";
        }
        return "Unknown";
    }

    struct ResourceUseIndexIdentityHash
    {
        size_t operator()(const ResourceIdentity &identity) const noexcept
        {
            hgl::hash::FNV1aHasher64 hasher;
            hasher << identity.HighWord() << identity.LowWord();
            return static_cast<size_t>(uint64(hasher));
        }
    };

    /// 一次查询的归因（诊断与测试核对用）。
    struct UseIndexReport
    {
        UseIndexVerdict verdict          = UseIndexVerdict::Unindexed;
        uint32          indexed_sets     = 0;   ///< 命中该身份的集合数
        uint32          live_submits     = 0;   ///< 命中集合中仍未证明完成的提交数
        uint32          unproven         = 0;   ///< 标记为永久不可证明的用途数
        uint32          recording        = 0;   ///< 命中该身份且仍在录制/已录制的集合数
        uint32          resubmittable    = 0;   ///< 命中该身份且仍可能再次提交的集合数
        uint32          held             = 0;   ///< 命中该身份且用途槽仍由所有者持有的集合数
        uint32          snapshot_ref_failed = 0;   ///< 查询快照或集合引用分配失败时未能纳入的命中集合数（⇒ Unknown）
        bool            fully_covered    = false; ///< 该身份是否声明为「全部用途都登记」
        bool            coverage_lost    = false; ///< 该身份存在漏账（登记失败）⇒ 永不判 Empty/Complete
    };

    class ResourceUseIndex
    {
    public:

        static constexpr int      kDefaultCapacity = 0;  ///< 生产默认动态；>0仅用于测试显式预算
        static constexpr int      kClosedLimit     = 0;  ///< 生产默认动态；>0仅用于测试显式预算

        /// 测试注入：模拟查询快照预分配失败，或第二个集合追加/引用登记失败。
        /// 后者用于证明部分成功后的已取引用会被完整归还并回收引用表条目。
        enum QuerySnapshotFaultForTesting : uint32
        {
            kQuerySnapshotFaultNone          = 0,
            kQuerySnapshotFaultReserve       = 1u << 0,
            kQuerySnapshotFaultSecondAdd     = 1u << 1,
            kQuerySnapshotFaultSecondSetRef  = 1u << 2,
        };

        struct Stats
        {
            uint32 live_entries       = 0;
            uint32 capacity           = 0;
            uint32 coverage_entries   = 0;
            uint32 unproven_entries   = 0;
            uint64 register_calls     = 0;   ///< 所有 Register* 入口调用次数（含拒绝与去重）
            uint64 registered         = 0;
            uint64 deduplicated       = 0;
            uint64 unregistered       = 0;
            uint64 forget_calls       = 0;   ///< 所有 Forget* 入口调用次数（含未删除与拒绝）
            uint64 forgotten          = 0;   ///< 由 Forget* 实际从索引删除身份的次数
            uint64 rejected_invalid   = 0;   ///< 空集合或不可用身份导致的登记拒绝
            uint64 rejected_sealed    = 0;   ///< 版本封存规则导致的登记/Forget 拒绝
            uint64 rejected_capacity  = 0;   ///< 容量不足或分配失败导致的登记拒绝
            uint64 queries            = 0;
            uint64 unindexed_queries  = 0;
            uint64 empty_queries      = 0;
            uint64 pending_queries    = 0;
            uint64 complete_queries   = 0;
            uint64 unknown_queries    = 0;
            uint64 snapshot_ref_failed_queries = 0;
            uint64 coverage_lost_queries = 0;
            uint64 closed_identities    = 0;   ///< 当前已闭入的身份数
            uint64 closed_registrations = 0;   ///< 闭入后被拒绝的用途登记数
            uint64 closed_overflow      = 0;   ///< 闭入容量不足导致本次关闭被拒的次数
        };

    private:

        struct Entry
        {
            ResourceIdentity key;
            ResourceUseSet *  set        = nullptr;
            uint32            slot_epoch = 0;
        };

        struct IdentityRecord
        {
            ValueArray<Entry> holders;
            bool              closed    = false;
            bool              coverage  = false;
            bool              unproven  = false;
        };

        hgl::UnorderedMap<ResourceIdentity, IdentityRecord, ResourceUseIndexIdentityHash> identities;

        uint32 live_entries = 0;
        uint32 coverage_entries = 0;
        uint32 unproven_entries = 0;
        uint32 closed_entries = 0;

        /// 闭入身份的显式测试预算。生产默认0表示动态，不设固定上限。
        int closed_limit = kClosedLimit;

        /// 连漏账身份都记不下来（上限耗尽）⇒ 全局保守：任何查询都返回 Unknown。
        bool coverage_incomplete = false;

        /**
         * 查询在飞引用。
         *
         * 查询在释放索引锁之后才询问集合，因此必须保证快照里的集合在查询结束前
         * 不被析构；集合析构则通过 `DetachSetAndWait` 等这些引用归零。两者都不
         * 持有对方需要的锁（查询只在两段之间取集合锁），因此不会互等。
         */
        struct SetRef
        {
            const ResourceUseSet *set  = nullptr;
            uint32                refs = 0;
        };

        mutable ValueArray<SetRef> set_refs;
        mutable hgl::CondVar      ref_cond;

        /// 在飞 Query 计数：覆盖整个 Query（含尾部统计段）。只有归零才能析构索引。
        mutable uint32 in_flight_queries = 0;
        mutable bool   query_admission_closed = false;
        mutable hgl::CondVar query_drain_cond;

        /**
         * 外部访问租约计数。
         *
         * 内部在飞查询计数只覆盖「已经进入 Query」的调用者；调用者可能已经
         * 取得索引指针但还没进入查询。租约把「取得指针」与「准入检查」合并成
         * 一步，关闭必须等它归零才允许析构。
         */
        mutable uint32 access_refs = 0;

        bool BeginAccess() const noexcept;
        void EndAccess() const noexcept;

        friend class ResourceUseIndexAccess;

        /// 测试同步点（见 SetQueryBarrierForTesting）；生产恒为 nullptr。
        mutable void (*query_barrier)(void *) = nullptr;
        mutable void *query_barrier_user      = nullptr;

        /// 测试同步点：停在「快照引用已释放、尾部统计尚未取锁」的窗口。
        mutable void (*query_tail_barrier)(void *) = nullptr;
        mutable void *query_tail_barrier_user      = nullptr;

        /// 测试注入：预算时钟。生产恒为 nullptr ⇒ `GetMonotonicSec()`。
        /// 只用于证明「等待预算取自单调时钟而不是系统墙钟」，不得用于生产。
        mutable PreciseTime (*budget_clock)(void *) = nullptr;
        mutable void          *budget_clock_user    = nullptr;

        /// 本次预算的时间采样（单调时钟；测试可注入）。
        PreciseTime BudgetNow() const noexcept;
        int capacity_limit = kDefaultCapacity;

        /// 测试注入：在登记路径的 try 块内抛出，走与真实分配失败相同的 catch 分支。
        /// 生产恒为 false；不得用容量上限冒充分配失败（两者是不同分支）。
        bool inject_allocation_failure = false;

        /// 测试注入位掩码；生产恒为 None，不改变任何判定路径。
        uint32 inject_query_snapshot_fault = kQuerySnapshotFaultNone;

        mutable hgl::Mutex lock;
        mutable Stats      stats;

        /// 查询飞行登记：关闭准入后拒绝新查询（fail-closed）。
        bool BeginQueryFlight() const noexcept;
        void EndQueryFlight() const noexcept;

        /// 调用方必须已持 `lock`。
        bool DrainAccessAndQueriesLocked(double timeout_sec) noexcept;

        int FindEntry(const ResourceUseSet *set, const ResourceIdentity &key) const noexcept;
        int FindCoverage(const ResourceIdentity &key) const noexcept;
        int FindUnproven(const ResourceIdentity &key) const noexcept;
        int FindSetRef(const ResourceUseSet *set) const noexcept;

        /// @return false = 引用表无法扩容 ⇒ 调用方不得把该集合放进快照。
        bool AddSetRefLocked(const ResourceUseSet *set) const noexcept;
        void RemoveSetRefLocked(const ResourceUseSet *set) const noexcept;
        void DropSetRefLocked(const ResourceUseSet *set) const noexcept;
        void DropSetRef(const ResourceUseSet *set) const noexcept;

        /// 记录一条漏账身份。上限耗尽 ⇒ 置全局保守位（宁可不回收，不可误放行）。
        void MarkUnprovenLocked(const ResourceIdentity &key) noexcept;

        int  FindClosed(const ResourceIdentity &key) const noexcept;

        bool RegisterInternal(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                              bool *out_closed, bool mark_unproven, bool sealed_rejection);
        bool CloseIdentityInternal(const ResourceIdentity &key, bool reject_sealed);
        bool DeclareFullCoverageInternal(const ResourceIdentity &key);
        bool ForgetInternal(const ResourceIdentity &key, bool sealed_rejection);
        bool RegisterAdmitted(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                              bool *out_closed, bool mark_unproven);
        bool RegisterAuthorizedVersion(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                                       bool *out_closed, bool mark_unproven);
        bool CloseIdentityAuthorized(const ResourceIdentity &key);
        bool DeclareFullCoverageAuthorized(const ResourceIdentity &key);
        bool ForgetAuthorized(const ResourceIdentity &key);
        friend class ResourceUseSet;
        friend class ResourceVersionAuthority;

    public:

        ResourceUseIndex() = default;
        explicit ResourceUseIndex(const int capacity,
                                  const int closed_capacity = kClosedLimit);

        ResourceUseIndex(const ResourceUseIndex &) = delete;
        ResourceUseIndex &operator=(const ResourceUseIndex &) = delete;

        /**
         * 登记一条「集合正在使用该身份」。
         *
         * 由 `ResourceUseSet` 在用途槽新增成功后调用；重复登记同一个
         * (set,key,epoch) 幂等。容量不足 ⇒ false，调用方不得假设已可查询。
         *
         * @param out_closed 非空时回填「该身份已被 `CloseIdentity` 关闭」。此时条目
         *        **仍然登记**（宁可多记，不可漏账），但调用方必须放弃对应的 GPU 命令
         *        并释放这次用途。返回 false 只表示容量/分配失败。
         * @param mark_unproven 失败时是否把身份记为永久漏账。调用方会整体回滚
         *        （命令不发出）时必须传 false：这次用途不存在，留下的漏账只会
         *        让该身份永久无法退休。
         */
        bool Register(ResourceUseSet *set, const ResourceIdentity &key, const uint32 slot_epoch,
                      bool *out_closed = nullptr, bool mark_unproven = true);

        /**
         * 关闭该身份的新用途准入（闭入的线性化点）。
         *
         * 与 `Register` 共用索引锁，因此「受理退休」与「登记用途」有唯一先后：
         *  - 先登记、后关闭 ⇒ 该条目被后续 `Query` 看到（判 Pending，等待收敛）；
         *  - 先关闭、后登记 ⇒ `Register` 回填 `out_closed`，调用方必须放弃该命令。
         * 关闭只影响新用途，不撤销既有条目；幂等。
         *
         * @return false = 关闭**没有**被记录（容量不足/分配失败）。此时该身份
         *         不能视为已闭入，调用方必须让对应退休保持等待，绝不可放行销毁；
         *         无关身份不受影响，槽位可由其他身份的 `Forget` 释放后重试。
         */
        bool CloseIdentity(const ResourceIdentity &key);

        /// 撤销一次**未产生任何用途**的关闭（登记回滚/创建失败）。仍有条目时拒绝。
        bool ReopenIdentity(const ResourceIdentity &key);

        /// 该身份是否已关闭新用途准入（诊断与测试用）。
        bool IsIdentityClosed(const ResourceIdentity &key) const noexcept;

        /// 集合释放全部用途（重置/丢弃/终态）时注销自己的全部登记项。
        void UnregisterSet(const ResourceUseSet *set);

        /**
         * 集合析构前调用：摘除登记并等待所有在飞查询退出。
         *
         * 必须在**不持有集合自身锁**时调用 —— 在飞查询要取集合锁才能结束，
         * 持锁等待会互等。返回后不再有查询可达该对象，可以安全析构。
         */
        void DetachSetAndWait(const ResourceUseSet *set);

        /// 注销单个身份（用途槽被显式释放时）。
        void Unregister(const ResourceUseSet *set, const ResourceIdentity &key);

        /**
         * 声明某身份的全部用途都经过登记（覆盖完整）。
         *
         * 只有生产者能证明「该缓冲的所有使用路径都会 RecordResourceUse」时才可
         * 声明。未声明 ⇒ 无登记项时返回 `Unindexed`，退休侧保守等待，绝不把
         * 「索引里没有」当成「没有被使用」。
         */
        bool DeclareFullCoverage(const ResourceIdentity &key);

        bool IsFullCoverage(const ResourceIdentity &key) const noexcept;

        /// 身份已死（载荷销毁）时摘除登记与覆盖声明，避免键被长期占用。
        void Forget(const ResourceIdentity &key);

        /**
         * 汇合该身份当前的全部用途证据。
         *
         * 无登记项且未声明覆盖完整 ⇒ `Unindexed`（保守）；无登记项且覆盖完整
         * ⇒ `Empty`。任一命中集合报告冻结/隔离/不可证明 ⇒ `Unknown`。
         */
        UseIndexVerdict Query(const ResourceIdentity &key, UseIndexReport &out) const;

        /**
         * 只读归因：把命中该身份的每个 `ResourceUseSet` 的 label 与状态写进 `out`。
         *
         * 为什么需要它：`Query()` 只汇合成一个 `Pending`，无法回答「是谁还持有」。
         * 关闭诊断必须能指出持有者，否则只能在 GC 门口猜着兜底。
         *
         * 与 `Query()` 共用同一套寿命安全契约（在飞查询计数 + 集合引用快照），
         * 但**不写任何统计**——诊断调用不得污染证据计数。准入已关闭时输出
         * `admission-closed`，不做任何解引用。
         *
         * 本方法只用于诊断，不得参与任何退休裁决。
         */
        void DescribeHolders(const ResourceIdentity &key, AnsiString &out) const;

        Stats GetStats() const;
        int   GetCapacity() const noexcept { return capacity_limit; }
        int   GetClosedCapacity() const noexcept { return closed_limit; }
        uint32 EntryCount() const;
        uint32 ClosedCount() const;

        /// 在飞查询引用表当前条目数（诊断/测试：不得随已见集合数无界增长）。
        uint32 SetRefCount() const;

        /**
         * 测试专用同步点：在「证据已取完、快照引用尚未释放」的窗口调用一次。
         *
         * 该窗口正是重绑定/析构与在飞查询真正交错的时刻。生产不设置（默认
         * nullptr），因此不改变任何语义。回调里**不得**再调用本索引的接口。
         */
        void SetQueryBarrierForTesting(void (*fn)(void *), void *user) const noexcept;

        /**
         * 测试假同步点：在「快照引用已释放、尾部统计尚未取锁」的窗口调用一次。
         *
         * 该窗口证明「集合引用归零 ≠ Query 已返回」：索引可以被析构的唯一判据是
         * `InFlightQueryCount()==0`，不是 `SetRefCount()==0`。生产不设置。
         */
        void SetQueryTailBarrierForTesting(void (*fn)(void *), void *user) const noexcept;

        /**
         * 测试注入：替换关闭预算的时钟采样（生产必须保持 nullptr）。
         *
         * 用于证明总预算取自单调时钟：注入一个快速前进的时钟时，即使真实时间
         * 远未到预算，等待也必须立即结束。不得注入会倒退的时钟——那只会延长
         * 等待，本身就不是界内行为的证明。
         */
        void SetBudgetClockForTesting(PreciseTime (*fn)(void *), void *user) const noexcept;

        /// 在飞 Query 数（含尾部统计段）。
        uint32 InFlightQueryCount() const noexcept;

        /// 当前持有的访问租约数（诊断/测试）。关闭必须同时排空它。
        uint32 AccessCount() const noexcept;

        /**
         * 关闭访问准入并等待租约与在飞 Query 归零。
         *
         * 关闭后新访问租约与 `Query` 都失败：`Query` 返回 `Unknown`（保守，
         * 不放行），访问租约返回空。返回 true 才表示索引可安全析构；false 时
         * 必须保留索引，不得 delete。
         *
         * `timeout_sec` 是**一次关闭**的总预算（不是每次唤醒各给一份）：
         * 虚假唤醒只继续等待剩余预算；`<= 0` 只做一次非阻塞检查。
         */
        bool CloseQueryAdmissionAndWait(double timeout_sec) noexcept;

        /**
         * 等待访问租约与在飞 `Query` 归零，但**不**永久关闭查询准入。
         *
         * 用于「外部准入已由控制块封住，退休侧仍需要按身份查询证据」的分阶段
         * 关闭：`ResourceUseIndexControl` 的 `closing` 位拒绝新的外部租约，
         * 本方法只负责证明此刻没有外部访问者停留在索引里。真正销毁索引时
         * 才用 `CloseQueryAdmissionAndWait`。
         */
        bool DrainAccessAndQueries(double timeout_sec) noexcept;

        /**
         * 测试注入：让下一次 `Register` 在分配路径上走失败分支。
         *
         * 容量耗尽在 `Register` 里是**另一个**分支（先判 `capacity_limit`），
         * 用容量用例无法证明异常路径的回滚与保守标记。生产不得开启。
         */
        void SetAllocationFailureForTesting(const bool on) noexcept
        {
            hgl::MutexLock guard(&lock);
            inject_allocation_failure = on;
        }

        /**
         * 测试注入：让后续查询在快照分配/引用登记的指定阶段失败。
         *
         * 与容量上限无关；用于证明所有失败分支 fail-closed、释放已取引用且
         * 不向引用表残留条目。传 kQuerySnapshotFaultNone 清除注入。生产不得开启。
         */
        void SetQuerySnapshotFaultForTesting(const uint32 fault_mask) noexcept
        {
            hgl::MutexLock guard(&lock);
            inject_query_snapshot_fault = fault_mask;
        }
    };//class ResourceUseIndex

    /**
     * 用途索引的**寿命引脚**：只延长控制块/索引的寿命，不计入关闭等待。
     *
     * 与 `ResourceUseIndexAccess` 的区别是关闭语义：
     *   · `ResourceUseIndexAccess` 是一份「准入租约」，关闭必须等它归零；
     *   · 本引脚只表示「内部持有者（命令单元的使用集合）仍持有索引裸指针，
     *     析构时必须能安全向它注销」，因此只占寿命引用。
     *
     * 为什么必须分开：内部持有者的寿命由依赖树决定，而依赖树只能在排空成功
     * 之后才拆除。若引脚也计入准入，关闭就会出现「等依赖树释放 → 依赖树等
     * 关闭成功」的循环，实际结果只能是永久阻塞或部分拆除。
     */
    class ResourceUseIndexPin
    {
        friend class ResourceUseIndexControl;

        ResourceUseIndex *             index = nullptr;
        const ResourceUseIndexControl *owner = nullptr;

    public:

        ResourceUseIndexPin() = default;
        ResourceUseIndexPin(const ResourceUseIndexPin &) = delete;
        ResourceUseIndexPin &operator=(const ResourceUseIndexPin &) = delete;

        ResourceUseIndexPin(ResourceUseIndexPin &&other) noexcept
            : index(other.index), owner(other.owner)
        {
            other.index = nullptr;
            other.owner = nullptr;
        }

        ResourceUseIndexPin &operator=(ResourceUseIndexPin &&other) noexcept
        {
            if (this == &other)
                return *this;

            Reset();
            index = other.index;
            owner = other.owner;
            other.index = nullptr;
            other.owner = nullptr;
            return *this;
        }

        ~ResourceUseIndexPin() { Reset(); }

        /// 定义在控制块之后：归还寿命引用可能在归零时销毁控制块。
        void Reset() noexcept;

        bool IsValid() const noexcept { return index != nullptr; }
        explicit operator bool() const noexcept { return index != nullptr; }

        ResourceUseIndex * Get() const noexcept { return index; }
        ResourceUseIndex * operator->() const noexcept { return index; }
    };

    /**
     * 用途索引控制块：把「设备级访问门 + 索引对象寿命」放进一个可被访问者
     * 独立持有的一层，而不是挂在 `DeviceRuntimeState` 的成员上。
     *
     * 为什么必须独立：`DeviceRuntimeState` 的析构（及其互斥量/条件变量）不受访问者
     * 控制。只要还有「已读控制指针、正在进入准入」的调用者或已交付的访问租约，
     * 销毁控制块就会让它们踩到已析构的锁。因此：
     *   · 所有者（设备属性）持一份引用；每个 acquire 窗口与每个访问租约各持一份；
     *   · 引用归零才销毁索引与门；
     *   · `ReleaseOwner()` 先封准入，再释放所有者引用；剩余引用由访问者归还。
     *
     * 这不是新的证据权威：它只延长「门 + 索引」的寿命，不放宽任何用途判定。
     * `ResourceUseIndexAccess` 由本控制块交付时即持有这份引用。
     */
    class ResourceUseIndexControl
    {
        mutable hgl::atom_uint32 refs{1};
        ResourceUseIndex *index = nullptr;

        mutable hgl::Mutex   gate;
        mutable hgl::CondVar acquire_cond;
        mutable uint32       acquiring = 0;
        mutable bool         closing   = false;
        /// 退休期管理访问是否仍开放。外部准入关闭只是「不再接受新用途」，
        /// 管理侧仍需取证；真正销毁依赖树之前必须单独封住并排空它。
        mutable bool         retirement_closed = false;

        mutable void (*acquire_barrier)(void *) = nullptr;
        mutable void *acquire_barrier_user      = nullptr;

    public:

        explicit ResourceUseIndexControl(ResourceUseIndex *target) noexcept
            : index(target) {}

        ResourceUseIndexControl(const ResourceUseIndexControl &) = delete;
        ResourceUseIndexControl &operator=(const ResourceUseIndexControl &) = delete;

        ~ResourceUseIndexControl()
        {
            // 真正销毁时才永久封住查询准入。若仍有访问者/查询未退出（理论上
            // 引用计数应已归零），删除索引会让它们踩到已释放对象，因此
            // 记错并**保留**索引，不把「关不上」当成「已关上」。
            if (index && !index->CloseQueryAdmissionAndWait(0.0))
            {
                MLogErrorF(ECSCore,"[CLOSE] 用途索引在控制块析构时仍有访问者：保留索引对象（access={} in_flight={}），拒绝以删除冒充关闭",
                          index->AccessCount(), index->InFlightQueryCount());
                index = nullptr;   // 所有权随之放弃：宁可泄漏，也不制造悬垂访问
                return;
            }

            delete index;
            index = nullptr;
        }

        /// 访问者持有一份引用：必须在门内成功取得后才调用。
        void RetainLease() const noexcept { refs.fetch_add(1); }

        /// 归还一份引用；归零时销毁控制块与索引。
        void ReleaseLease() const noexcept
        {
            if (refs.fetch_sub(1) == 1)
                delete const_cast<ResourceUseIndexControl *>(this);
        }

        /// 所有者析构：封住新准入并交还自己的引用（不得等待访问者）。
        void ReleaseOwner() noexcept;

        bool HasIndex() const noexcept;
        bool IsClosing() const noexcept;

        /// 是否已无 acquire 窗口、访问租约与在飞查询（可安全销毁）。
        bool IsQuiescent() const noexcept;

        uint32 AccessCount() const noexcept;
        uint32 InFlightQueryCount() const noexcept;

        /// 封准入 → 等 acquire 窗口 → 关查询准入 → 等租约/在飞查询。
        /// 返回 false ⇒ 索引仍有访问者，**不得**销毁；调用方必须保留上下文。
        bool Shutdown(double timeout_sec) noexcept;

        /**
         * 退休期结束：永久关闭 `AcquireForRetirement()` 并排空全部在飞访问。
         *
         * 必须在销毁访问者依赖的对象（模块/池/依赖树）之前成功；失败时不得
         * 销毁那些对象，保留上下文并如实返回非成功。幂等。
         */
        bool CloseRetirementAdmissionAndWait(double timeout_sec) noexcept;

        bool IsRetirementOpen() const noexcept
        {
            hgl::MutexLock guard(&gate);
            return !retirement_closed;
        }

        void SetAcquireBarrierForTesting(void (*fn)(void *), void *user) noexcept
        {
            acquire_barrier      = fn;
            acquire_barrier_user = user;
        }

        /// 取得访问租约；关闭后返回空租约（且不持有额外引用）。
        ResourceUseIndexAccess Acquire() const noexcept;

        /**
         * 管理侧证据访问（退休专用）：**不受** `closing` 限制。
         *
         * 外部准入关闭只表示「不再接受新的录制/查询」，不能剥夺管理侧取得退休
         * 证据的能力。本租约仍计入索引在飞访问（`AccessCount`），因此控制块
         * 真正销毁前必须全部归还；未归还不允许销毁，调用方按超时/阻塞处理。
         */
        ResourceUseIndexAccess AcquireForRetirement() const noexcept;

        /**
         * 取得**寿命引脚**：只保证控制块/索引在引脚归零前不会被销毁，不计入
         * `IsQuiescent()` / `Shutdown()` 的等待条件。关闭开始后仍允许已有内部
         * 持有者补取（它们持有的是同一份寿命需求），但会拒绝为新用途登记。
         *
         * @param require_open true ⇒ 关闭开始后返回空引脚（用于「申请新准入」）；
         *                     false ⇒ 只要索引仍在就交付（用于内部持有者补取）。
         */
        ResourceUseIndexPin Pin(bool require_open = true) const noexcept;
    };

    /**
     * 索引访问租约：取得指针与准入检查在同一临界区内完成。
     *
     * 调用方**不得**跨调用保存裸 `ResourceUseIndex*`：索引所有者关闭时先封住
     * 新租约，再等待既有租约与在飞查询归零，只有成功后才销毁索引。租约为空
     * 表示索引已关闭或不存在，调用方必须按保守结论处理（`Query` ⇒ `Unknown`，
     * 登记 ⇒ 拒绝）。
     *
     * 由 `ResourceUseIndexControl` 交付的租约同时持有控制块引用：即使设备属性
     * 先析构，门与索引仍存活到本租约归零。
     */
    class ResourceUseIndexAccess
    {
        ResourceUseIndex *index = nullptr;
        const ResourceUseIndexControl *owner = nullptr;

    public:

        ResourceUseIndexAccess() = default;

        explicit ResourceUseIndexAccess(ResourceUseIndex *const target) noexcept
            : index(target)
        {
            if (index && !index->BeginAccess())
                index = nullptr;
        }

        /**
         * 由控制块交付：`owner` 的引用已由调用方在门内 `RetainLease()`。
         * 准入失败时租约为空，但引用仍由本对象持有，直到 `Reset()` ——
         * 这样控制块不会在调用方尚未退出 acquire 窗口时被销毁。
         */
        ResourceUseIndexAccess(const ResourceUseIndexControl *const control,
                               ResourceUseIndex *const target) noexcept
            : index(target), owner(control)
        {
            if (index && !index->BeginAccess())
                index = nullptr;
        }

        ResourceUseIndexAccess(const ResourceUseIndexAccess &) = delete;
        ResourceUseIndexAccess &operator=(const ResourceUseIndexAccess &) = delete;

        ResourceUseIndexAccess(ResourceUseIndexAccess &&other) noexcept
            : index(other.index), owner(other.owner)
        {
            other.index = nullptr;
            other.owner = nullptr;
        }

        ResourceUseIndexAccess &operator=(ResourceUseIndexAccess &&other) noexcept
        {
            if (this == &other)
                return *this;

            Reset();
            index = other.index;
            owner = other.owner;
            other.index = nullptr;
            other.owner = nullptr;
            return *this;
        }

        ~ResourceUseIndexAccess()
        {
            Reset();
        }

        void Reset() noexcept
        {
            if (index)
            {
                index->EndAccess();
                index = nullptr;
            }

            if (owner)
            {
                const ResourceUseIndexControl *const control = owner;
                owner = nullptr;
                control->ReleaseLease();
            }
        }

        bool IsValid() const noexcept { return index != nullptr; }
        explicit operator bool() const noexcept { return index != nullptr; }

        ResourceUseIndex * Get() const noexcept { return index; }
        ResourceUseIndex * operator->() const noexcept { return index; }
    };

    inline void ResourceUseIndexControl::ReleaseOwner() noexcept
    {
        bool dead = false;

        {
            hgl::MutexLock guard(&gate);

            closing = true;

            dead = (refs.fetch_sub(1) == 1);
        }

        if (dead)
            delete this;
    }

    inline bool ResourceUseIndexControl::HasIndex() const noexcept
    {
        hgl::MutexLock guard(&gate);
        return index != nullptr;
    }

    inline bool ResourceUseIndexControl::IsClosing() const noexcept
    {
        hgl::MutexLock guard(&gate);
        return closing;
    }

    inline bool ResourceUseIndexControl::IsQuiescent() const noexcept
    {
        hgl::MutexLock guard(&gate);

        if (acquiring != 0)
            return false;

        if (!index)
            return true;

        return index->AccessCount() == 0 && index->InFlightQueryCount() == 0;
    }

    inline uint32 ResourceUseIndexControl::AccessCount() const noexcept
    {
        return index ? index->AccessCount() : 0u;
    }

    inline uint32 ResourceUseIndexControl::InFlightQueryCount() const noexcept
    {
        return index ? index->InFlightQueryCount() : 0u;
    }

    inline bool ResourceUseIndexControl::Shutdown(const double timeout_sec) noexcept
    {
        if (!index)
            return true;

        const bool   bounded  = timeout_sec > 0.0;
        const double deadline = bounded ? hgl::GetMonotonicSec() + timeout_sec : 0.0;

        {
            hgl::MutexLock guard(&gate);

            closing = true;

            while (acquiring != 0)
            {
                if (!bounded)
                    return false;   // 非正超时：只做一次非阻塞检查

                const double remaining = deadline - hgl::GetMonotonicSec();

                if (remaining <= 0.0)
                    return false;

                acquire_cond.Wait(&gate, remaining);
            }
        }

        if (!bounded)
            return index->DrainAccessAndQueries(0.0);

        const double remaining = deadline - hgl::GetMonotonicSec();

        return index->DrainAccessAndQueries(remaining > 0.0 ? remaining : 0.0);
    }

    inline bool ResourceUseIndexControl::CloseRetirementAdmissionAndWait(const double timeout_sec) noexcept
    {
        if (!index)
        {
            hgl::MutexLock guard(&gate);
            retirement_closed = true;
            return true;
        }

        const bool   bounded  = timeout_sec > 0.0;
        const double deadline = bounded ? hgl::GetMonotonicSec() + timeout_sec : 0.0;

        {
            hgl::MutexLock guard(&gate);

            retirement_closed = true;

            while (acquiring != 0)
            {
                if (!bounded)
                    return false;

                const double remaining = deadline - hgl::GetMonotonicSec();

                if (remaining <= 0.0)
                    return false;

                acquire_cond.Wait(&gate, remaining);
            }
        }

        if (!bounded)
            return index->CloseQueryAdmissionAndWait(0.0);

        const double remaining = deadline - hgl::GetMonotonicSec();

        return index->CloseQueryAdmissionAndWait(remaining > 0.0 ? remaining : 0.0);
    }

    inline ResourceUseIndexAccess ResourceUseIndexControl::Acquire() const noexcept
    {
        ResourceUseIndex *target = nullptr;

        {
            hgl::MutexLock guard(&gate);

            if (closing || !index)
                return ResourceUseIndexAccess();

            ++acquiring;

            // 在门内取引用：所有者只能在门内释放自己的引用，因此这里不会
            // 出现「刚检查完、控制块就被销毁」的窗口。
            RetainLease();
            target = index;
        }

        // 测试同步点：已登记 acquiring 且已释放门，租约尚未构造。
        if (acquire_barrier)
            acquire_barrier(acquire_barrier_user);

        ResourceUseIndexAccess access(this, target);

        {
            hgl::MutexLock guard(&gate);

            if (acquiring > 0)
                --acquiring;

            if (acquiring == 0)
                acquire_cond.Broadcast();
        }

        if (!access.IsValid())
            access.Reset();   // acquire 窗口已退出，可以安全归还引用

        return access;
    }

    inline ResourceUseIndexAccess ResourceUseIndexControl::AcquireForRetirement() const noexcept
    {
        ResourceUseIndex *target = nullptr;

        {
            hgl::MutexLock guard(&gate);

            if (!index || retirement_closed)
                return ResourceUseIndexAccess();

            // 与 `Acquire` 同一窗口计数：最终封门必须能等待「已取引用、尚未
            // 进入访问」的调用者，否则会把正在进场的管理访问误判为已排空。
            ++acquiring;
            RetainLease();
            target = index;
        }

        ResourceUseIndexAccess access(this, target);

        {
            hgl::MutexLock guard(&gate);

            if (acquiring > 0)
                --acquiring;

            if (acquiring == 0)
                acquire_cond.Broadcast();
        }

        if (!access.IsValid())
            access.Reset();

        return access;
    }

    inline ResourceUseIndexPin ResourceUseIndexControl::Pin(const bool require_open) const noexcept
    {
        ResourceUseIndexPin pin;

        hgl::MutexLock guard(&gate);

        if (!index)
            return pin;

        if (require_open && closing)
            return pin;

        // 与 Acquire 同一把门：所有者只能在门内释放自己的引用，因此这里
        // 取到的引用一定覆盖本指针的剩余寿命。
        RetainLease();

        pin.index = index;
        pin.owner = this;
        return pin;
    }

    inline void ResourceUseIndexPin::Reset() noexcept
    {
        if (owner)
        {
            const ResourceUseIndexControl *const control = owner;
            owner = nullptr;
            index = nullptr;
            control->ReleaseLease();
            return;
        }

        index = nullptr;
    }
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
