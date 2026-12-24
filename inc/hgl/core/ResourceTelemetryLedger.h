#pragma once

/**
 * ResourceTelemetryLedger —— 全局资源健康账本。
 *
 * 只做汇总，不做判定：各注册表把自己的 `GenerationalSlotMap::Stats` 推上来，
 * 本账本给出**按资源大类**的活跃数、峰值、容量、分配/释放总数，以及最关键的
 * 两项「安全指标」：
 *
 *   · stale_resolve（代际失配拦截次数）—— 每一次都代表「有一个持有者拿着已失效
 *     的句柄来解析」。正常运行时应当恒为 0；非 0 说明代码里有跨生命周期持有。
 *   · generation_wrap（槽位代际回绕次数）—— 20 位代际回绕后，理论上极旧的句柄
 *     可能重新命中。非 0 说明该槽位复用次数已达百万级，必须提高警惕。
 *
 * 为什么把这两项单独拎出来：句柄化之后，"读到了别人的对象"这种事故不再表现为
 * 崩溃或错画，而是表现为这个计数上涨。把它做成全局可见量，才能让
 * `DebugBridge` / `ulre-render` 主动发现而不是等美术说"模型不对"。
 *
 * ── 边界契约（rh-p1b，违反任意一条都属于调用方缺陷）─────────────────────
 *
 * 1. 写侧单线程（生产口径）：`Publish` / `Unpublish` / `RefreshAll` 必须在**拥有该槽表的
 *    线程**上调用。生产实现里这三类调用全部落在主线程 / 渲染线程：发布与注销发生在各
 *    注册表与资产的构造、登记、`Release`、析构点；周期重读只有唯一一处
 *    （`GraphicsContext::DrainDeferredResources` 里的 `RefreshAll()`）。因此本账本
 *    **不**承诺多线程写侧安全，也不提供把发布点迁到工作线程的许可。
 *    账本互斥量串行化的是账本自身状态，**不**串行化槽表内容：重读（`GetStats()`）发生在
 *    账本锁内，但槽表本身的并发修改它管不了 —— 第 3 条的租约只保证「重读不会解引用已
 *    释放的表」，它把内存安全与线程安全分开：租约治悬垂，不治数据竞争。若将来要把某个
 *    发布者的重读挪离属主线程，必须同时给该槽表配自己的同步，而不是依赖账本锁。
 *    Debug 下另设写侧重入守卫（rh-p2-c4）：Publish/Unpublish/RefreshAll 入口在加锁前
 *    以原子 exchange 检出「写侧进行中再次进入写侧」，致命报错并放弃本次写以避免非递归
 *    锁死锁。CMCore 无公开当前线程身份原语，故守卫只能检出重入/并发这一可观测违反，
 *    无法判定调用线程是否属主（无跨线程归属检测）；同线程归属仍由本契约约束。Release 为空。
 * 2. 读侧任意线程：`GetSnapshot` / `Get` / `GetPublisherCount` / `HasStaleResolve`
 *    只读，可从 `DebugBridge` 服务线程调用；一次快照的行与顶层合计取自**同一次加锁**，
 *    因此协议响应内部自洽（不会出现「行加起来不等于合计」）。
 * 3. 槽表寿命：发布者行登记的**槽表地址只作身份**，账本不再解引用它。重读凭据是一份
 *    **同步租约**：提升控制存储的弱引用 + 校验槽表寿命凭据（`IsTableAlive()`），两者都
 *    成立才可读，且读的是被强引用钉住的**存储本体**（控制存储刻意比 facade 活得久：
 *    借用租约各持一份强引用）。检查与使用作用在同一对象上，故不存在 check-then-destroy
 *    窗口。`Unpublish` 仍应在属主析构函数体内、成员销毁之前调用以定格终值；若属主违约
 *    （表已析构而未注销），账本判定租约失效：保留**最后一次有效重读**的行并归档，
 *    就地收回该发布者，绝不触碰已释放内存 —— 越界访问不可接受，宁可少一次刷新。
 *    收回次数由 `GetStalePublisherRetireCount()` 单独累计：任何非 0 增量都等于一份
 *    「某属主注销晚于槽表析构」的运行期见证，测试与诊断据此判定契约是否被遵守。
 * 4. 只读不消费：遥测只用 `GetStats()` / `PendingReleaseCount()`，绝不使用
 *    `TakePendingReleased()` 之类会**取走**状态的接口 —— 采集不得改变被采集对象。
 * 5. 安全计数按「控制存储身份」归档，不按发布者行：同一 kind 的两张表各有自己的
 *    `SafetySource`，互不串数；某张表的最后一个发布者注销后，它的
 *    stale_resolve / generation_wrap 会并入该 kind 的历史累计（`retired_*`）继续可见
 *    —— 表可以消失，事故记录不能跟着消失。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/GenerationalSlotMap.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/sync/Mutex.h>
#include <hgl/sync/Atomic.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    class ResourceTelemetryLedger
    {
    public:

        struct Row
        {
            ResourceKind kind        = ResourceKind::Invalid;
            uint32 live              = 0;   ///< 当前存活
            uint32 peak              = 0;   ///< 历史峰值
            uint32 capacity          = 0;   ///< 槽位容量
            uint64 total_acquired    = 0;
            uint64 total_released    = 0;
            uint64 stale_resolve     = 0;   ///< 代际失配拦截（安全指标）
            uint64 generation_wrap   = 0;   ///< 代际回绕（安全指标）
            uint64 rejected          = 0;   ///< 非法参数被拒
            uint64 estimated_bytes   = 0;   ///< 估算占用（live × 每条字节数；0 = 未提供）

            // ── 生命周期（rh8-lifecycle-metrics，字段口径见
            //    doc/resource-handle-lifecycle-metrics-fields.md）────────────
            uint32 borrowed_slots    = 0;   ///< 瞬时：当前持有借用的槽位数
            uint64 borrow_acquired   = 0;
            uint64 borrow_released   = 0;
            uint64 borrow_rejected   = 0;   ///< 含下列两类
            uint64 borrow_rejected_stale   = 0;
            uint64 borrow_rejected_closing = 0;
            uint64 blocked_release   = 0;   ///< 释放因借用被推迟的次数
            uint64 deferred_released = 0;   ///< 推迟载荷真正被收割的次数
            uint32 pending_releases  = 0;   ///< 瞬时：推迟表里尚未收割的载荷数
            uint64 unleased_peek     = 0;   ///< 无租约裸指针窥探次数
            uint32 reserved_slots    = 0;   ///< 瞬时：已预留未提交的登记槽
            uint64 registration_rejected = 0;
        };

        struct Snapshot
        {
            ValueArray<Row> rows;
            uint64 total_live          = 0;
            uint64 total_stale_resolve = 0;
            uint64 total_generation_wrap = 0;
            uint64 total_pending_releases = 0;
            uint64 total_borrowed_slots   = 0;

            // 健康/诊断字段与行数据在**同一把锁**内读出：协议侧一次响应只能
            // 来自同一时刻的账本状态，分行加锁再拼装会混入不同瞬间的计数。
            uint64 publish_rejected       = 0;   ///< 发布被拒次数（表满 / 空 owner）
            uint64 refresh_all_count      = 0;   ///< RefreshAll 调用次数
            int    refreshable_publishers = 0;   ///< 最近一次 RefreshAll 重读的发布者数
            uint32 breach_close           = 0;   ///< 进程级违约关闭累计（原子量读取）
        };

    private:

        struct Entry
        {
            Row  row;
            uint32 peak = 0;        ///< 聚合峰值：跨发布者、跨时间的最大 simultaneous live
            uint64 retired_stale = 0;
            uint64 retired_wrap = 0;
            bool used = false;
        };

        // A weak store identity distinguishes a re-published table from a new
        // table at the same address without retaining the resource itself.
        struct SafetySource
        {
            ResourceKind kind;
            uint64 stale = 0;
            uint64 wrap = 0;
            uint64 archived_stale = 0;
            uint64 archived_wrap = 0;
            int publishers = 0;

            explicit SafetySource(ResourceKind k) : kind(k) {}
            virtual ~SafetySource() = default;
            virtual bool Matches(const void *store) const = 0;

            /**
             * 重读租约是否有效（rh-p1c-table-lifetime）。
             *
             * 名字刻意不叫 `IsAlive()`：账本要判的是「**槽表 facade** 是否仍在世」，
             * 而控制存储会因借用租约的强引用活得更久，「存储可达」是错误的判据 ——
             * 正是它把已析构的 facade 当成可用对象（悬空读）。
             */
            virtual bool IsTableAlive() const = 0;
        };

        template<typename Tag, typename Payload>
        struct SafetySourceFor : SafetySource
        {
            using Store = hgl::ResourceControlStore<Tag, Payload>;
            WeakPtr<Store> store;

            SafetySourceFor(ResourceKind kind, const SharedPtr<Store> &s)
                : SafetySource(kind), store(s) {}

            bool Matches(const void *other) const override
            {
                // 空身份不与任何来源匹配：已失效来源的 lock() 同样得到空指针，
                // 若放任「空 == 空」相等，新表会继承旧表的安全计数。
                if (!other)
                    return false;

                const auto self = store.lock();
                return self.valid() && self.get() == other;
            }

            /**
             * 提升弱引用并校验槽表寿命凭据，成功即返回一份**同步读取租约**。
             *
             * 返回的强引用把控制存储钉住在位，读取期间不会有人释放它，因此租约本身
             * 就是内存安全的保证 —— 不需要额外的栅栏或互斥量。失败（存储已释放，或
             * facade 已析构）返回空租约。
             */
            SharedPtr<Store> AcquireLease() const
            {
                const auto pinned = store.lock();
                if (!pinned.valid() || !pinned->IsTableAlive())
                    return SharedPtr<Store>();

                return pinned;
            }

            bool IsTableAlive() const override
            {
                return AcquireLease().valid();
            }
        };

        /// 单个发布者最近一次推送的原始行。
        ///
        /// 同一 `ResourceKind` 可能有多个发布者（例如每个 RenderPass 各有一张
        /// 管线槽表）。旧实现直接按 kind 覆盖，后发的把先发的顶掉，账本显示的
        /// live 只是「最后一个通道」的数。这里按键登记，读取时再聚合。
        ///
        /// 帧边界一致快照（rh8-snapshots）需要「重读」：借用归还不逐次发布（每帧逐次
        /// 代价过高），由 `RefreshAll()` 统一重读一次。重读**不走** `slots` 地址，
        /// 走 `safety_source` 持有的控制存储租约（rh-p1c-table-lifetime）—— 见下面
        /// 边界契约第 3 条。
        struct Publisher
        {
            const void  *owner = nullptr;
            ResourceKind kind  = ResourceKind::Invalid;
            Row          row;
            bool         used  = false;

            /// 槽表地址：仅作身份与诊断输出，**禁止解引用**（寿命不受账本控制）。
            const void  *slots_identity = nullptr;
            uint64       bytes_per_slot = 0;           ///< 估算占用口径
            /**
             * 按租约重读本行；置空表示「该发布者的槽表已析构，永久失去重读能力」，
             * 由 `RefreshAll` / `DetachPublisher` 负责收尾注销。
             */
            void       (*refresh)(Publisher &self) = nullptr;
            SafetySource *safety_source = nullptr;
        };

        static constexpr int kMaxPublishers = 64;

        Entry     entries[static_cast<int>(ResourceKind::Count)];
        Publisher publishers[kMaxPublishers];
        ManagedArray<SafetySource> safety_sources;
        uint64 publish_rejected = 0;    ///< 发布被拒次数（表满 / 空 owner；不静默丢数据）
        int       refreshable_publishers = 0;   ///< 最近一次 RefreshAll 重读的发布者数
        uint64    refresh_all_count = 0;        ///< RefreshAll 调用次数
        /**
         * 因「槽表已析构而发布者未注销」被收回的重读租约次数（rh-p1c-table-lifetime）。
         *
         * 这是**属主违约计数**：正常路径下恒为 0（注销发生在属主析构函数体内）。
         * 非 0 说明某处让槽表先于 `Unpublish` 死了 —— 账本已挡住悬空读，但缺陷在调用方。
         */
        uint64    stale_publisher_retire = 0;

        /// 调试线程（`GetSnapshot`/`Get`）与主线程（Publish/Unpublish/RefreshAll）的串行化。
        mutable hgl::Mutex lock;

#ifdef _DEBUG
        // 写侧重入守卫（rh-p2-c4，边界契约第 1 条）。非递归 mutex 下同线程重入会死锁；
        // 守卫在加锁前用原子 exchange 检出重入/并发写，致命报错并放弃本次写。仅 Debug。
        hgl::atom_bool write_in_progress{false};
        uint64 write_reentrancy_detected = 0;

        struct WriteReentrancyGuard
        {
            hgl::atom_bool &flag;
            uint64 &detected;
            bool engaged;

            WriteReentrancyGuard(hgl::atom_bool &f, uint64 &d)
                : flag(f), detected(d), engaged(!f.exchange(true))
            {
                if (!engaged)
                {
                    ++detected;
                    MLogFatalF(ECSCore,"ResourceTelemetryLedger 写侧重入/并发：违反单线程写侧契约（边界契约第 1 条）");
                }
            }

            ~WriteReentrancyGuard()
            {
                if (engaged)
                    flag.store(false);
            }
        };
#endif

        void Rebuild(const ResourceKind kind)
        {
            const int index = static_cast<int>(kind);

            if (index <= 0 || index >= static_cast<int>(ResourceKind::Count))
                return;

            uint64 live = 0, capacity = 0;
            uint64 acquired = 0, released = 0;
            uint64 stale = entries[index].retired_stale;
            uint64 wrap = entries[index].retired_wrap;
            uint64 rejected = 0, bytes = 0;
            uint64 borrow_acquired = 0, borrow_released = 0, borrow_rejected = 0;
            uint64 borrow_rejected_stale = 0, borrow_rejected_closing = 0;
            uint64 blocked_release = 0, deferred_released = 0, unleased_peek = 0;
            uint64 registration_rejected = 0;
            uint64 borrowed_slots = 0, pending_releases = 0, reserved_slots = 0;
            bool   any = false;

            for (int i = 0; i < kMaxPublishers; ++i)
            {
                const Publisher &p = publishers[i];

                if (!p.used || p.kind != kind)
                    continue;

                any       = true;
                live      += p.row.live;
                capacity  += p.row.capacity;
                acquired  += p.row.total_acquired;
                released  += p.row.total_released;
                bool first_source = true;
                for (int j = 0; j < i; ++j)
                    if (p.safety_source && publishers[j].used
                        && publishers[j].safety_source == p.safety_source)
                    {
                        first_source = false;
                        break;
                    }
                // 来源为空（注册中途失败）时无安全计数可累加。
                if (first_source && p.safety_source)
                {
                    stale += p.safety_source->stale;
                    wrap  += p.safety_source->wrap;
                }
                rejected  += p.row.rejected;
                bytes     += p.row.estimated_bytes;

                borrowed_slots       += p.row.borrowed_slots;
                borrow_acquired      += p.row.borrow_acquired;
                borrow_released      += p.row.borrow_released;
                borrow_rejected      += p.row.borrow_rejected;
                borrow_rejected_stale   += p.row.borrow_rejected_stale;
                borrow_rejected_closing += p.row.borrow_rejected_closing;
                blocked_release      += p.row.blocked_release;
                deferred_released    += p.row.deferred_released;
                pending_releases     += p.row.pending_releases;
                unleased_peek        += p.row.unleased_peek;
                reserved_slots       += p.row.reserved_slots;
                registration_rejected+= p.row.registration_rejected;
            }

            Entry &entry = entries[index];

            if (!any)
            {
                // 没有发布者时只保留峰值与已归档的安全事件。
                entry.row  = Row();
                entry.row.kind = kind;
                entry.row.peak = entry.peak;
                entry.row.stale_resolve = stale;
                entry.row.generation_wrap = wrap;
                entry.used = (entry.peak != 0 || stale != 0 || wrap != 0);
                return;
            }

            entry.used = true;

            entry.row.kind             = kind;
            entry.row.live             = static_cast<uint32>(live > 0xFFFFFFFFull ? 0xFFFFFFFFull : live);
            entry.row.capacity         = static_cast<uint32>(capacity > 0xFFFFFFFFull ? 0xFFFFFFFFull : capacity);
            entry.row.total_acquired   = acquired;
            entry.row.total_released   = released;
            entry.row.stale_resolve    = stale;
            entry.row.generation_wrap  = wrap;
            entry.row.rejected         = rejected;
            entry.row.estimated_bytes  = bytes;

            entry.row.borrowed_slots       = static_cast<uint32>(borrowed_slots > 0xFFFFFFFFull ? 0xFFFFFFFFull : borrowed_slots);
            entry.row.borrow_acquired      = borrow_acquired;
            entry.row.borrow_released      = borrow_released;
            entry.row.borrow_rejected      = borrow_rejected;
            entry.row.borrow_rejected_stale   = borrow_rejected_stale;
            entry.row.borrow_rejected_closing = borrow_rejected_closing;
            entry.row.blocked_release      = blocked_release;
            entry.row.deferred_released    = deferred_released;
            entry.row.pending_releases     = static_cast<uint32>(pending_releases > 0xFFFFFFFFull ? 0xFFFFFFFFull : pending_releases);
            entry.row.unleased_peek        = unleased_peek;
            entry.row.reserved_slots       = static_cast<uint32>(reserved_slots > 0xFFFFFFFFull ? 0xFFFFFFFFull : reserved_slots);
            entry.row.registration_rejected= registration_rejected;

            if (entry.row.live > entry.peak)
                entry.peak = entry.row.live;

            entry.row.peak = entry.peak;
        }

        /**
         * 从**已钉住的控制存储**取一行（重读的唯一取数路径）。
         *
         * 参数刻意是 `Store` 而不是 `GenerationalSlotMap`：facade 的 `GetStats()` 与
         * `PendingReleaseCount()` 本来就只是转发到存储，按存储取数与按表取数结果完全等价，
         * 却不再依赖 facade 的寿命。调用方必须先取得租约（`AcquireLease()`），
         * 于是「检查」与「使用」作用在同一个被强引用钉住的对象上。
         */
        template<typename Tag, typename Payload>
        static void FillRowFromStore(Row &row, const ResourceKind kind,
                                     const hgl::ResourceControlStore<Tag, Payload> &store,
                                     const uint64 bytes_per_slot)
        {
            const auto stats = store.GetStats();

            row.kind            = kind;
            row.live            = stats.live_count;
            row.capacity        = stats.slot_count;
            row.total_acquired  = stats.total_acquired;
            row.total_released  = stats.total_released;
            row.stale_resolve   = stats.stale_resolve_count;
            row.generation_wrap = stats.generation_wrap_count;
            row.rejected        = stats.reject_count;
            row.estimated_bytes = bytes_per_slot
                ? static_cast<uint64>(stats.live_count) * bytes_per_slot
                : 0;
            row.peak            = stats.live_count;

            // 生命周期字段（rh8-lifecycle-metrics）：全部直接来自槽表统计，
            // 发布者不需要额外参数（调用点签名不变）。
            row.borrowed_slots        = stats.borrowed_count;
            row.borrow_acquired       = stats.borrow_acquired;
            row.borrow_released       = stats.borrow_released;
            row.borrow_rejected       = stats.borrow_rejected;
            row.borrow_rejected_stale = stats.borrow_rejected_stale;
            row.borrow_rejected_closing = stats.borrow_rejected_closing;
            row.blocked_release       = stats.blocked_release_count;
            row.deferred_released     = stats.deferred_released;
            row.pending_releases      = store.PendingReleaseCount();
            row.unleased_peek         = stats.unleased_peek_count;
            row.reserved_slots        = stats.reserved_count;
            row.registration_rejected = stats.registration_rejected;
        }

        /**
         * 帧边界重读：只经 `safety_source` 的**同步租约**取数（rh-p1c-table-lifetime）。
         *
         * 旧实现解引用 `self.slots`（facade 地址）。当借用把控制存储的寿命续得比表更长时，
         * 「地址非空」与「存储可达」都不构成该地址仍可读的证据，属主违约未注销就会读到
         * 已析构对象（已复现 0xC0000005）。现在租约失败即置空 `refresh` 并保留上一次
         * 有效行，交由 `RefreshAll` / `DetachPublisher` 收尾注销，本函数绝不再碰 facade。
         *
         * 下面的向下转型不是猜测：`refresh` 与 `safety_source` 只会在 `PublishFor` 的
         * 同一个模板实例、同一次调用里配对建立（换来源时先 `DetachPublisher` 再重建），
         * 故 `refresh == &RefreshPublisher<Tag,Payload>` 蕴含来源类型为
         * `SafetySourceFor<Tag,Payload>`。
         */
        template<typename Tag, typename Payload>
        static void RefreshPublisher(Publisher &self)
        {
            using Source = SafetySourceFor<Tag, Payload>;

            Source *source = self.safety_source
                ? static_cast<Source *>(self.safety_source)
                : nullptr;

            const auto store = source ? source->AcquireLease() : SharedPtr<typename Source::Store>();

            if (!store.valid())
            {
                // 表已析构（或存储已释放）：失去重读能力，保留最后一次有效重读的行。
                self.refresh = nullptr;
                return;
            }

            FillRowFromStore(self.row, self.kind, *store, self.bytes_per_slot);

            if (source)
            {
                source->stale = self.row.stale_resolve;
                source->wrap = self.row.generation_wrap;
            }
        }

        void PruneSafetySources()
        {
            // 判据是「槽表是否仍在世」，不是「存储是否可达」：表已析构后来源不再能
            // 产生新数值，其值已在最后一个发布者注销时并入 retired_*，可以安全丢弃。
            for (int i = safety_sources.GetCount() - 1; i >= 0; --i)
                if (safety_sources[i]->publishers == 0 && !safety_sources[i]->IsTableAlive())
                    safety_sources.DeleteOwnedElementAtPosition(i);
        }

        void DetachPublisher(Publisher &publisher)
        {
            SafetySource *source = publisher.safety_source;
            const ResourceKind kind = publisher.kind;

            // 注销前做最后一次重读，把「表还在时的终值」定格进归档。
            // 租约失效（槽表已析构）⇒ refresh 自行置空，此处保留上一次重读的行，
            // 绝不为了补一条计数去解引用已释放内存（宁可少一次刷新，不可越界访问）。
            if (publisher.refresh)
            {
                publisher.refresh(publisher);

                if (!publisher.refresh)
                    ++stale_publisher_retire;   // 属主违约：表先于 Unpublish 死亡
            }

            if (source)
            {
                --source->publishers;

                if (source->publishers == 0)
                {
                    Entry &entry = entries[static_cast<int>(kind)];
                    source->archived_stale = source->stale;
                    source->archived_wrap = source->wrap;
                    entry.retired_stale += source->archived_stale;
                    entry.retired_wrap += source->archived_wrap;
                }
            }

            publisher = Publisher();
            Rebuild(kind);
        }

        template<typename Tag, typename Payload>
        void PublishFor(const void *owner, const ResourceKind kind,
                        const GenerationalSlotMap<Tag, Payload> &slots,
                        const uint64 bytes_per_slot)
        {
#ifdef _DEBUG
            WriteReentrancyGuard write_guard(write_in_progress, write_reentrancy_detected);
            if (!write_guard.engaged)
                return;
#endif
            // 空 owner 的发布者永远无法注销（Unpublish(nullptr) 是空操作），
            // 登记即留下悬空发布者 ⇒ 必须在触碰发布者表之前拒绝并计数。
            if (!owner)
            {
                hgl::MutexLock guard(&lock);
                ++publish_rejected;
                return;
            }

            const int index = static_cast<int>(kind);

            if (index <= 0 || index >= static_cast<int>(ResourceKind::Count))
                return;

            hgl::MutexLock guard(&lock);

            Publisher *free_slot = nullptr;
            Publisher *target    = nullptr;

            for (int i = 0; i < kMaxPublishers; ++i)
            {
                Publisher &p = publishers[i];

                if (!p.used)
                {
                    if (!free_slot)
                        free_slot = &p;
                    continue;
                }

                if (p.owner == owner && p.kind == kind)
                {
                    target = &p;
                    break;
                }
            }

            if (!target)
            {
                if (!free_slot)
                {
                    ++publish_rejected;   // 表满：宁可报错也不覆盖别人的行
                    return;
                }

                target = free_slot;
            }

            const auto store = slots.ShareControlStore();
            SafetySource *source = nullptr;

            if (target->used && target->safety_source
                && target->safety_source->Matches(store.get()))
                source = target->safety_source;
            else
            {
                PruneSafetySources();
                for (int i = 0; i < safety_sources.GetCount(); ++i)
                    if (safety_sources[i]->kind == kind && safety_sources[i]->Matches(store.get()))
                    {
                        source = safety_sources[i];
                        break;
                    }
            }

            if (!source)
                source = safety_sources.CreateDerived<SafetySourceFor<Tag, Payload>>(kind, store);

            // 来源分配失败 ⇒ 拒绝登记这条发布者行：没有来源，安全计数会随发布者
            // 一起消失（注销时无处归档），宁可显式报错也不要静默丢数。
            if (!source)
            {
                ++publish_rejected;
                return;
            }

            if (target->used && target->safety_source != source)
                DetachPublisher(*target);

            if (!target->used)
            {
                if (source->publishers == 0)
                {
                    Entry &entry = entries[index];
                    entry.retired_stale -= source->archived_stale;
                    entry.retired_wrap -= source->archived_wrap;
                    source->archived_stale = 0;
                    source->archived_wrap = 0;
                }

                ++source->publishers;
                target->used = true;
                target->owner = owner;
                target->kind = kind;
                target->safety_source = source;
            }

            // 行内容取自控制存储（单一取数实现：`FillRowFromStore`）。此后每次帧边界
            // 重读都重新走租约，见 `RefreshAll()`；`slots_identity` 只留作身份/诊断。
            FillRowFromStore(target->row, kind, *store, bytes_per_slot);
            source->stale = target->row.stale_resolve;
            source->wrap = target->row.generation_wrap;

            target->slots_identity   = &slots;
            target->bytes_per_slot   = bytes_per_slot;
            target->refresh          = &RefreshPublisher<Tag, Payload>;

            Rebuild(kind);
        }

    public:

        /**
         * 帧边界一致快照（rh8-snapshots）：按已登记发布者的槽表**重读**一遍统计。
         *
         * 为什么需要：借用归还、推迟收割都发生在槽表内部，那些路径拿不到账本，
         * 若在那里逐次发布，代价随借用次数线性增长（热路径上是不可接受的）。
         * 因此约定「归还后不发布」，由帧边界统一重读一次 —— 读到的就是
         * 「本帧所有推迟收割已做完」之后的真实状态，而不是各发布者上一次推送时刻
         * 拼起来的、彼此不同步的旧行。
         *
         * 代价：每个已登记发布者一次控制存储统计读取（按槽位数线性，与表容量同阶），
         * 发布者上限 `kMaxPublishers`。
         *
         * 重读经**同步租约**取数（rh-p1c-table-lifetime）：租约失败的发布者（属主的槽表
         * 已析构却没注销）就地注销 —— 保留它最后一次有效重读的行并归档安全计数，腾出表槽，
         * 并计入 `GetStalePublisherRetireCount()`。因此本函数一旦能跑，就绝不会读到悬空地址。
         */
        void RefreshAll()
        {
#ifdef _DEBUG
            WriteReentrancyGuard write_guard(write_in_progress, write_reentrancy_detected);
            if (!write_guard.engaged)
                return;
#endif
            hgl::MutexLock guard(&lock);
            bool touched[static_cast<int>(ResourceKind::Count)] = {};

            int refreshed = 0;

            for (int i = 0; i < kMaxPublishers; ++i)
            {
                Publisher &p = publishers[i];

                if (!p.used || !p.refresh)
                    continue;

                p.refresh(p);

                if (!p.refresh)
                {
                    // 租约失效：槽表已析构而未注销。就地收回，不再让它占着发布者表槽。
                    ++stale_publisher_retire;
                    DetachPublisher(p);
                    continue;
                }

                touched[static_cast<int>(p.kind)] = true;
                ++refreshed;
            }

            for (int i = 1; i < static_cast<int>(ResourceKind::Count); ++i)
            {
                if (touched[i])
                    Rebuild(static_cast<ResourceKind>(i));
            }

            // 收回过租约就把已失效来源一并清掉，避免泄漏型发布者攒着不放。
            if (stale_publisher_retire != 0)
                PruneSafetySources();

            refreshable_publishers = refreshed;
            ++refresh_all_count;
        }

#ifdef _DEBUG
        /// 调试/测试专用（rh-p2-c4）：持外层写侧守卫模拟「写侧进行中」，再嵌套调用
        /// Unpublish，返回重入守卫是否检出并拦截了嵌套写。正常代码不得调用。
        bool DebugProbeWriteReentry()
        {
            WriteReentrancyGuard outer(write_in_progress, write_reentrancy_detected);
            if (!outer.engaged)
                return false;
            const uint64 before = write_reentrancy_detected;
            Unpublish(reinterpret_cast<const void *>(1));   // 非空 owner ⇒ 命中入口守卫
            return write_reentrancy_detected == before + 1;
        }
#endif

        /// 因「槽表已析构而未注销」被收回的重读租约次数。
        /// 诊断用：正常恒为 0，非 0 即某个属主违反了注销时序契约（边界契约第 3 条）。
        uint64 GetStalePublisherRetireCount() const
        {
            hgl::MutexLock guard(&lock);
            return stale_publisher_retire;
        }

        /// 最近一次 `RefreshAll()` 实际重读的发布者数（诊断：0 = 没有任何发布者登记）
        int GetRefreshablePublisherCount() const
        {
            hgl::MutexLock guard(&lock);
            return refreshable_publishers;
        }

        /// 当前仍登记在册的发布者数（不触发重读；注销/泄漏诊断用）
        int GetPublisherCount() const
        {
            hgl::MutexLock guard(&lock);

            int count = 0;

            for (int i = 0; i < kMaxPublishers; ++i)
                if (publishers[i].used)
                    ++count;

            return count;
        }

        /// `RefreshAll()` 被调用的次数（诊断：帧边界是否真的在取快照）
        uint64 GetRefreshAllCount() const
        {
            hgl::MutexLock guard(&lock);
            return refresh_all_count;
        }

        /**
         * 用一张代际槽表的统计刷新某资源大类（单发布者 / 兼容入口）。
         *
         * `bytes_per_slot` 非 0 时同时更新估算占用（live × bytes）。
         * 峰值只在变高时刷新 —— 它回答的是「历史上同时有多少」，不是当前值。
         *
         * 身份就是**槽表地址本身**：同一张表重复推送只更新自己那一行，
         * 注销用 `Unpublish(&slots)`（与带 owner 的重载同一个注销入口）。
         * 仍应在槽表析构前注销以定格终值；漏注销不会再变成悬空读，代价是那一行
         * 停在最后一次有效重读的值并被立即收回（见 `GetStalePublisherRetireCount()`）。
         */
        template<typename Tag, typename Payload>
        void Publish(const GenerationalSlotMap<Tag, Payload> &slots,
                     const uint64 bytes_per_slot = 0)
        {
            PublishFor(&slots, ResourceKindOf<Tag>::value, slots, bytes_per_slot);
        }

        /**
         * 带发布者身份的推送：同一 kind 的多个发布者各自登记一行，读取时聚合。
         *
         * `owner` 必须是稳定且唯一的地址（通常传注册表 `this`），同一 owner 重复
         * 推送只更新自己那一行；`Unpublish(owner)` 用于注销。
         * 空 owner 被拒绝并计入 publish_rejected —— 无法注销的发布者不得登记。
         *
         * 注销应发生在属主析构函数体内（成员销毁之前），这样归档进 `retired_*` 的才是
         * 该表的真实终值。漏注销是安全的：重读走控制存储租约，表一死就收回该发布者，
         * 账本不再解引用该地址 —— 但会留下 `stale_publisher_retire` 计数作为违约证据。
         */
        template<typename Tag, typename Payload>
        void Publish(const void *owner, const GenerationalSlotMap<Tag, Payload> &slots,
                     const uint64 bytes_per_slot = 0)
        {
            PublishFor(owner, ResourceKindOf<Tag>::value, slots, bytes_per_slot);
        }

        /// 注销某发布者的全部行（注册表/通道析构时调用），并重算受影响的大类。
        void Unpublish(const void *owner)
        {
            if (!owner)
                return;

#ifdef _DEBUG
            WriteReentrancyGuard write_guard(write_in_progress, write_reentrancy_detected);
            if (!write_guard.engaged)
                return;
#endif
            hgl::MutexLock guard(&lock);

            for (int i = 0; i < kMaxPublishers; ++i)
            {
                Publisher &p = publishers[i];

                if (!p.used || p.owner != owner)
                    continue;

                DetachPublisher(p);
            }
            PruneSafetySources();
        }

        /// 取某大类的当前行（未发布过则返回空白行）
        Row Get(const ResourceKind kind) const
        {
            const int index = static_cast<int>(kind);
            if (index <= 0 || index >= static_cast<int>(ResourceKind::Count))
                return Row();

            hgl::MutexLock guard(&lock);
            return entries[index].used ? entries[index].row : Row();
        }

        /// 取全量快照（调试/协议侧使用）
        Snapshot GetSnapshot() const
        {
            Snapshot snapshot;

            hgl::MutexLock guard(&lock);

            for (int i = 1; i < static_cast<int>(ResourceKind::Count); ++i)
            {
                if (!entries[i].used)
                    continue;

                snapshot.rows.Add(entries[i].row);
                snapshot.total_live += entries[i].row.live;
                snapshot.total_stale_resolve += entries[i].row.stale_resolve;
                snapshot.total_generation_wrap += entries[i].row.generation_wrap;
                snapshot.total_pending_releases += entries[i].row.pending_releases;
                snapshot.total_borrowed_slots   += entries[i].row.borrowed_slots;
            }

            snapshot.publish_rejected       = publish_rejected;
            snapshot.refresh_all_count      = refresh_all_count;
            snapshot.refreshable_publishers = refreshable_publishers;
            snapshot.breach_close           = GetResourceBreachCloseTotal();

            return snapshot;
        }

        /// 账本发布者表满被拒次数（不静默丢数；健康判据的一票否决项）。
        uint64 GetPublishRejected() const
        {
            hgl::MutexLock guard(&lock);
            return publish_rejected;
        }

        /// 是否有任何一类报告过「代际失配拦截」。健康检查的一票否决项。
        bool HasStaleResolve() const
        {
            hgl::MutexLock guard(&lock);

            for (int i = 1; i < static_cast<int>(ResourceKind::Count); ++i)
                if (entries[i].used && entries[i].row.stale_resolve != 0)
                    return true;

            return false;
        }

        void Reset()
        {
#ifdef _DEBUG
            WriteReentrancyGuard write_guard(write_in_progress, write_reentrancy_detected);
            if (!write_guard.engaged)
                return;
#endif
            hgl::MutexLock guard(&lock);

            for (int i = 0; i < static_cast<int>(ResourceKind::Count); ++i)
                entries[i] = Entry();

            for (int i = 0; i < kMaxPublishers; ++i)
                publishers[i] = Publisher();

            safety_sources.Clear();
            publish_rejected = 0;
            refreshable_publishers = 0;
            refresh_all_count = 0;
            stale_publisher_retire = 0;
        }

        /// 发布者表满导致的丢弃次数（诊断用；正常恒为 0）
        uint64 GetPublishRejectedCount() const { return GetPublishRejected(); }
    };

    /// 进程级账本（注册表在帧边界推送；调试侧只读快照）
    inline ResourceTelemetryLedger &GetResourceTelemetryLedger()
    {
        static ResourceTelemetryLedger ledger;
        return ledger;
    }
}//namespace hgl
