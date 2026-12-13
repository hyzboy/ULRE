#pragma once

/**
 * ResourceDependencyGraph —— 资源之间的**持久依赖边**（R2-2）。
 *
 * 与 CPU 短借用的分工（两者不可混用）：
 *
 *   短借用：不阻止逻辑失效，只阻止物理回收，直到作用域结束。
 *   持久依赖：**阻止受理卸载**。只要还有依赖者，被依赖资源的卸载请求必须返回
 *            `BlockedByDependents`，资源保持有效、身份不变；解除最后一条依赖后
 *            才允许重试。
 *
 * 典型边：模板 → 几何、材质 → 纹理、材质 → 配方、批 → 管线。
 *
 * 为什么必须能反向查询：卸载被拒时调用方需要知道**是谁**在依赖它，否则只能看到
 * 一个"卸载失败"，无法推进。`ListDependents` 就是这条可操作性。
 *
 * 关于「跨域」：不同资源类型天然属于不同域（模板域 vs 几何域），因此跨域边是
 * **正常且必需**的，不能一概拒绝。本类拒绝的是：
 *   - 依赖端**域已关闭/不存在**（登记给一个已消亡的 owner 毫无意义）；
 *   - 自环；
 *   - 任何成环（A→B→…→A），环会让"解除依赖后重试"永远无法到达；
 *   - 表已关闭（设备重建后旧边一律作废，必须重建）。
 *
 * 线程契约（`rh2-dependency-admission`）：本类自带一把**串行化边界** `serial`。
 * 每个公开入口整体持锁，因此「查依赖 → 判准入 → 关闭」这类多步判断不会被另一
 * 线程的登记/归还插进来。需要跨多步持有同一边界的外部准入路径（域关闭准入、
 * 卸载准入）用 `Boundary`（或 `LockBoundary`/`UnlockBoundary`）一次持锁，并在
 * 持有期间只调用 `*UnderBoundary` 入口 —— `hgl::Mutex` **非递归**，边界内再调
 * 普通公开入口会自锁死。锁序固定为：本图 `serial` → 域注册表 / 控制块存储。
 *
 * 存储：边本身存在一条线性数组里（`GetEdges()` 是唯一权威顺序）。**反向索引**
 * 是由它派生的只读缓存（`rev_head`/`rev_link`），任何一次改动都会递增
 * `mutation_seq` 使其失效并在下一次反向查询时重建；缓存分配失败就退回线性扫描
 * —— 因此反向查询**永不失败**，也不存在"两份数据不一致"的窗口：索引里的每个
 * 下标都指向权威数组的同一条边。这样既拿到了反向查询的 O(1) 定位，又不引入
 * 一份需要手工同步的第二状态。
 *
 * 两种登记方式（`rh2-dependencies`）：
 *
 *   `Add()`   —— 手动登记。幂等，必须显式 `Remove()` 才消失；即使同时存在租约，
 *                `Remove()` 也只取消手动登记（边由剩余租约继续持有）。
 *   `Acquire()` —— 字段级租约 `ResourceDependencyLease`。可移动、可独立归还，
 *                同一对端点的不同字段用不同 `reason` 区分；每条租约归还一次，
 *                计数归零且无手动登记时边自动消失。租约对象析构即归还。
 *
 * 分配安全：本类的 `noexcept` 接口不会让内存在半途失败 —— 所有可能分配的容器
 * 操作都先在一处 `try/catch` 里预留，失败只累加 `rejected_allocation`
 * （或反向索引的 `reverse_rebuild_failed`），已有边与计数一律不变。
 * 测试可用 `SetFaultInjectionForTesting()` 在每个真实分配点强制失败一次。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceAuthority.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/Smart.h>
#include <hgl/util/hash/FNV1a.h>
#include <hgl/sync/Atomic.h>
#include <hgl/sync/Mutex.h>

namespace hgl
{
    /// 类型无关的资源引用（用于依赖图的键）。128 位原样保存。
    struct ResourceRef
    {
        uint64 low  = 0;
        uint64 high = 0;

        ResourceRef() = default;

        ResourceRef(const uint64 low_word, const uint64 high_word)
            : low(low_word), high(high_word) {}

        template<typename Tag>
        static ResourceRef Of(const ResourceHandle<Tag> &handle)
        {
            return ResourceRef(handle.LowWord(), handle.HighWord());
        }

        bool IsValid() const noexcept { return high != 0; }

        /// 原始双字读取（与 `ResourceHandle::LowWord/HighWord` 同一线格式）。
        uint64 LowWord() const noexcept { return low; }
        uint64 HighWord() const noexcept { return high; }

        // ── 裸字读取：布局由 ResourceLineView 单点定义（句柄与图键共用）──

        uint32 KindField() const noexcept { return static_cast<uint32>(ResourceLineView::KindOf(low)); }

        ResourceKind Kind() const noexcept { return ResourceLineView::KindOf(low); }

        uint32 Index() const noexcept { return ResourceLineView::IndexOf(low); }

        uint32 Generation() const noexcept { return ResourceLineView::GenerationOf(low); }

        /// kind 是否落在已定义区间（未知 kind 的引用不能参与依赖登记）。
        bool HasDefinedKind() const noexcept { return ResourceLineView::KindDefined(low); }

        /// 句柄结构级有效：有 owner、有已定义 kind、代际非 0（0 保留给无效句柄）。
        bool IsStructureValid() const noexcept
        {
            return high != 0 && HasDefinedKind() && Generation() != 0;
        }

        bool operator==(const ResourceRef &rhs) const noexcept
        {
            return low == rhs.low && high == rhs.high;
        }

        bool operator!=(const ResourceRef &rhs) const noexcept
        {
            return !(*this == rhs);
        }

        /// 调用方必须自己保证类型正确（依赖图不保存 Tag）。
        template<typename Tag>
        ResourceHandle<Tag> As() const
        {
            return ResourceHandle<Tag>::FromRaw(low, high);
        }
    };

    class ResourceDependencyGraph;

    /**
     * 内部实现细节（不是给业务用的类型）：图的「存活信标」。
     *
     * 图强引用它；租约也强引用它（信标只有几个字节，比图本身长寿）。图析构时把
     * `graph` 置空，于是租约归还只是空操作。
     *
     * 为什么不用弱引用：`hgl::WeakPtr` 的赋值路径（`_Smart::inc_ref_weak`）在替换
     * 一个非空弱引用时会误用**强**引用释放，会把控制块的强计数凭空减一。租约归还
     * 恰好要「清空自己持有的引用」，正好踩中这条已存在的库缺陷。这里改用「信标 +
     * 析构时置空指针」达到同样的防悬空效果，且不依赖那条有问题的路径。
     *
     * 并发语义（rev-2026-12）：
     *   · `graph` 是原子量 —— 析构的写与调用方的读不构成数据竞争，读到空即
     *     「图已不可用」，无需额外推断；
     *   · `call_gate` 串行化「在途调用」与「析构置空」：析构必须等已进入的调用
     *     退出后才继续销毁，调用方进入时若已置空则只得到空结果，绝不解引用。
     *   · 锁序固定为 `call_gate → 图 serial`；图内部任何路径都不得反向获取本门。
     */
    struct ResourceDependencyGraphCookie
    {
        mutable hgl::Mutex call_gate;

        atom<ResourceDependencyGraph *> graph {nullptr};

        explicit ResourceDependencyGraphCookie(ResourceDependencyGraph &owner) noexcept
            : graph(&owner) {}
    };

    /**
     * 图寿命门的**作用域守卫**：在作用域内阻止图析构，并给出此刻可解引用的图。
     *
     * 只负责「调用期间图不会被销毁」这一件事，不替代图的 `serial`：
     * 需要跨多步原子性的调用仍要使用图的 `Boundary`。
     *
     * 构造时强引用信标（信标因此比图活得久），析构时先解锁再释放引用 ——
     * 不会出现「持锁销毁互斥量」。信标为空或图已析构时 `Get()` 返回 nullptr。
     */
    class ResourceDependencyGraphCallScope
    {
        SharedPtr<ResourceDependencyGraphCookie> beacon;
        ResourceDependencyGraph *                graph = nullptr;

    public:

        explicit ResourceDependencyGraphCallScope(
            const SharedPtr<ResourceDependencyGraphCookie> &shared) noexcept
            : beacon(shared)
        {
            if (!beacon.valid())
                return;

            beacon->call_gate.Lock();
            graph = beacon->graph.load(std::memory_order_acquire);
        }

        ~ResourceDependencyGraphCallScope()
        {
            if (beacon.valid())
                beacon->call_gate.Unlock();
        }

        ResourceDependencyGraphCallScope(const ResourceDependencyGraphCallScope &) = delete;
        ResourceDependencyGraphCallScope &operator=(const ResourceDependencyGraphCallScope &) = delete;

        /// 作用域内可安全调用的图；nullptr = 信标缺失或图已析构。
        ResourceDependencyGraph *Get() const noexcept { return graph; }

        explicit operator bool() const noexcept { return graph != nullptr; }
    };

    /**
     * 字段级持久依赖租约（`ResourceDependencyGraph::Acquire` 的返回物）。
     *
     * 语义：一条租约 = 「dependent 的某个字段（`reason`）正在使用 dependency」
     * 这一份事实。可移动、不可拷贝；每条租约**独立归还**，同一对端点的多条租约
     * 互不影响 —— 全部归还后该边才消失，卸载闸门随之放开。
     *
     * 归还途径：`Release()`、析构、被移动赋值覆盖。若边在此之前已被强制撤销
     * （`Remove` / `RemoveAllAs*` / `Close` / `Clear`）或图已析构，归还是空操作并
     * 计入 `stale_lease_releases`；这条租约不会被误记到后来重建的同名边上，
     * 因为边有序号 `serial`，租约记住的是自己那条边的序号。
     */
    class ResourceDependencyLease
    {
    public:

        ResourceDependencyLease() = default;

        ResourceDependencyLease(const ResourceDependencyLease &) = delete;
        ResourceDependencyLease &operator=(const ResourceDependencyLease &) = delete;

        ResourceDependencyLease(ResourceDependencyLease &&rhs) noexcept;
        ResourceDependencyLease &operator=(ResourceDependencyLease &&rhs) noexcept;

        ~ResourceDependencyLease();

        /// 是否仍持有一条已登记的依赖（被移动走 / 已归还为 false）。
        bool IsValid() const noexcept { return graph != nullptr; }

        ResourceRef GetDependent() const noexcept { return dependent; }
        ResourceRef GetDependency() const noexcept { return dependency; }
        const char *GetReason() const noexcept { return reason; }

        /// 权威边是否还在（图已析构、边被强制撤销 ⇒ false）。
        bool IsEdgeAlive() const noexcept;

        /// 主动归还。返回 true 表示确实从在世边上是减了一计数。
        bool Release() noexcept;

    private:

        friend class ResourceDependencyGraph;

        hgl::SharedPtr<ResourceDependencyGraphCookie> beacon;
        ResourceDependencyGraph *graph   = nullptr;   ///< 仅表「是否持有」；解引用前必须查 graph 非空
        ResourceRef              dependent;
        ResourceRef              dependency;
        const char              *reason  = nullptr;
        uint64                   serial  = 0;
    };

    /// 登记事务给出的一条依赖：被依赖方身份 + 诊断原因（只存静态字面量）。
    struct ResourceDependencySpec
    {
        ResourceRef dependency;
        const char *reason = nullptr;
    };

    class ResourceDependencyGraph
    {
    public:

        struct Edge
        {
            ResourceRef dependent;      ///< 依赖方（如模板）
            ResourceRef dependency;     ///< 被依赖方（如几何）
            const char *reason = nullptr;   ///< 诊断用；只存静态字面量
            uint64      serial = 0;     ///< 边的身份号（撤销后重建也是新号）
            uint32      leases = 0;     ///< 由 Acquire 持有、尚未归还的租约数
            bool        manual = false; ///< 由 Add 显式登记（必须显式 Remove）
        };

        struct Stats
        {
            uint32 edge_count        = 0;
            uint32 closing_count     = 0;
            uint32 closing_unknown   = 0;
            uint32 lost_dependencies = 0;
            bool   lost_dependencies_overflow = false;
            uint64 total_added       = 0;
            uint64 total_removed     = 0;
            uint64 rejected_self     = 0;
            uint64 rejected_cycle    = 0;
            uint64 rejected_dead     = 0;   ///< 端点域不存在/已关闭、或具体槽位已失效
            uint64 rejected_policy   = 0;   ///< 跨设备/跨 world 且策略不允许
            uint64 rejected_closing  = 0;   ///< 资源已进入退休准入关闭
            uint64 rejected_allocation = 0; ///< 边表扩容失败：失败不产生半条边
            uint64 rejected_closed   = 0;   ///< 图本身已关闭
            uint64 rejected_invalid  = 0;   ///< 句柄结构无效
            uint64 rejected_kind     = 0;   ///< kind 未定义，或与端点所在域的 kind 不符
            uint64 rejected_leased   = 0;   ///< Remove 遇仍在世的租约：只取消手动登记
            uint64 rejected_lease_busy = 0; ///< 出参租约仍持有上一条边，未先归还/移动走
            uint64 total_leased      = 0;   ///< Acquire 成功次数
            uint64 total_lease_returned = 0;///< 归还时命中在世边并减计数成功
            uint64 stale_lease_releases = 0;///< 归还时边已被强制撤销/图已析构
            uint64 reverse_rebuilds  = 0;   ///< 反向索引重建次数
            uint64 reverse_rebuild_failed = 0; ///< 反向索引分配失败，本次退回线性扫描
            uint64 query_failed_allocation = 0; ///< 列表查询预留失败：返回 -1 且不产生部分结果
            uint64 rejected_commit_revalidated = 0; ///< 提交期复检发现前提已变：整批拒绝
            uint64 rejected_close_busy = 0; ///< 准入式关闭/清空遇在世租约：拒绝且一字不动
            uint64 forced_teardown_leases = 0; ///< 强制 Close/Clear 当场摘掉的在世租约条数
            uint32 lease_held        = 0;   ///< 当前尚未归还的租约对象数
        };

        /**
         * 依赖集合的**身份级快照**（`rh2-dependency-admission`）。
         *
         * 只比条数会漏掉「等量替换」：一条依赖被解除、另一条同时补上，数量不变
         * 但依赖事实已经换人，卸载准入必须拒绝。`fingerprint` 取每条入边
         * `(dependent 身份, 边序号)` 的 FNV1a **之和** —— 求和可交换故与边序无关，
         * 又不是异或故保留重数；整个快照零分配。
         */
        struct DependencySet
        {
            uint32 count       = 0;
            uint64 fingerprint = 0;
            bool   valid       = false;   ///< 目标结构有效且快照确实取自一次原子读
        };

        enum class ClosingClaim : uint8
        {
            Accepted = 0,
            AlreadyClosing,
            Invalid,
            AuthorityUnavailable,
            EvidenceUnavailable,
            Stale,
            Closed,
            Capacity,
        };

    private:

        /// 环检测的三态结果：分配失败必须与「不成环」区分开，不能当成 false 放过。
        enum class CycleCheck
        {
            NotCyclic,
            Cyclic,
            AllocationFailed,
        };

        /// 端点预检的失败归因，与 `rejected_*` 一一对应（Register 与登记预检共用）。
        enum class EdgePrecheck
        {
            Ok,
            Closed,
            Invalid,
            Self,
            Kind,
            Dead,
            Policy,
            Closing,
        };

        /// 反向索引的一条链结点：指向权威边数组的下标 + 同桶下一条链。
        struct ReverseLink
        {
            uint32 edge = 0;
            uint32 next = 0;   ///< rev_link 下标 + 1，0 表示链尾
        };

        static constexpr uint32 kReverseBucketBits = 6;
        static constexpr uint32 kReverseBucketCount = 1u << kReverseBucketBits;

        ValueArray<Edge> edges;

        struct ClosingEntry
        {
            ResourceRef ref;
            uint64 serial = 0;
            bool evidence_lost = false;
        };

        ValueArray<ClosingEntry> closing_entries;
        ValueArray<ResourceRef> lost_dependencies;
        bool lost_dependencies_overflow = false;
        uint32 lost_dependency_capacity = 4096;
        uint64 next_closing_serial = 1;
        uint32 closing_capacity = 4096;

        /// 串行化边界。只读查询也要持锁（它们会重建反向索引、累加诊断计数）。
        /// Windows 临界区 / pthread 互斥量的初始化都不走堆，构造仍保持零分配。
        mutable hgl::Mutex serial;

        /// 只读查询也会累加诊断计数（反向索引回落次数），故为 mutable。
        mutable Stats stats;

        bool             closed       = false;
        uint64           next_serial  = 1;   ///< 边序号源，0 保留给「无序号」
        uint64           mutation_seq = 0;   ///< 任何改动都递增，用于反向索引失效

        /// 存活信标，首次发放租约时才创建（构造函数保持零分配）。
        hgl::SharedPtr<ResourceDependencyGraphCookie> beacon;

        mutable ValueArray<uint32>      rev_head;   ///< 桶 -> rev_link 下标 + 1
        mutable ValueArray<ReverseLink> rev_link;   ///< 与建索引时的边序一一对应
        mutable uint64  rev_built_seq = 0;
        mutable bool    rev_ready     = false;

        /// 环检测暂存：预留到位后遍历期间不再分配，失败只影响本次登记。
        /// `CheckCycle` 是 const 只读遍历，故暂存为 mutable。
        mutable ValueArray<ResourceRef> pending_scratch;
        mutable ValueArray<ResourceRef> visited_scratch;

        /**
         * 外部闭入探针：由管理器安装，用来表达「本图自身不知道、但已经进入待退休的
         * 身份」。份额注册表在最后一份归还时就把身份记为待交接，而退休簿可能因为
         * 域/容量等原因尚未受理；那段窗口里准入关闭不能只依赖 `closing_entries`。
         *
         * 探针在串行化边界内、于 `ValidateEndpoints` 中调用，因此必须无锁、无分配、
         * 且只读；实现方（`LastReturnHandoff`）只查注册表槽位。
         *
         * 线程契约：探针读取的是份额注册表（拥有者线程）。图若被多个线程登记依赖，
         * 调用方必须保证探针背后的数据没有并发写（例如只在拥有者线程登记依赖），
         * 否则探针读取与最后归还会构成数据竞争。本类不替调用方建立该同步。
         *
         * 同一张图会被多个资源类别共享（几何 / 图元 / 字体 / SSBO 各有自己的份额
         * 注册表），所以这里保存**全部**探针而不是最后一个：只留一个会让后安装者
         * 静默解除先安装者的准入关闭。
         */
        using ExternalClosingProbe = bool (*)(void *user, const ResourceRef ref);

        struct ExternalClosingProbeEntry
        {
            ExternalClosingProbe probe = nullptr;
            void *               user  = nullptr;
        };

        ValueArray<ExternalClosingProbeEntry> external_closing_probes;

        bool inject_edge_growth    = false;
        bool inject_scratch_growth = false;
        bool inject_reverse_growth = false;
        bool inject_beacon_growth  = false;
        bool inject_query_growth   = false;

    public:

        ResourceDependencyGraph() = default;

        ResourceDependencyGraph(const ResourceDependencyGraph &) = delete;
        ResourceDependencyGraph &operator=(const ResourceDependencyGraph &) = delete;
        ResourceDependencyGraph(ResourceDependencyGraph &&) = delete;
        ResourceDependencyGraph &operator=(ResourceDependencyGraph &&) = delete;

        // 析构后所有在世租约的归还自动变成空操作（信标里的 graph 被置空），不会悬空访问。
        ~ResourceDependencyGraph() noexcept
        {
            if (!beacon.valid())
                return;

            // 持寿命门置空：已进入的租约/准入调用必须先退出，之后才允许销毁本对象。
            // 门释放后信标继续存活（由租约强引用），但所有入口只能看到 nullptr。
            {
                hgl::MutexLock gate(&beacon->call_gate);
                beacon->graph.store(nullptr, std::memory_order_release);
            }
        }

    public:

        /**
         * 跨多步持有串行化边界的 RAII 守卫（空图 = 无操作）。
         *
         * 持有期间**只能**调用 `*UnderBoundary` 入口：锁非递归，再调普通公开
         * 入口会自锁死。域关闭准入靠它把「普查 → 身份失效 → 标记关闭」并成一步。
         */
        class Boundary
        {
            hgl::MutexLock lock;

        public:

            explicit Boundary(const ResourceDependencyGraph *graph) noexcept
                : lock(graph ? &graph->serial : nullptr)
            {
            }

            Boundary(const Boundary &) = delete;
            Boundary &operator=(const Boundary &) = delete;
        };

        /// 供不包含本头文件的调用方（域槽位表）经普查函数进入边界；必须配对使用。
        void LockBoundary() const noexcept { serial.Lock(); }
        void UnlockBoundary() const noexcept { serial.Unlock(); }

        ClosingClaim ClaimClosing(const ResourceRef target, uint64 &out_serial,
                                 uint64 *out_boundary_seq = nullptr)
        {
            out_serial = 0;
            if (out_boundary_seq)
                *out_boundary_seq = 0;
            hgl::MutexLock lock(&serial);
            if (closed)
                return ClosingClaim::Closed;
            if (!target.IsStructureValid())
                return ClosingClaim::Invalid;
            const SharedPtr<ResourceAuthority> authority =
                GetResourceAuthorityDirectory().Find(target.high);
            if (!authority)
                return ClosingClaim::AuthorityUnavailable;
            if (authority->Kind() != target.Kind() ||
                !authority->IsLiveRaw(target.low, target.high))
                return ClosingClaim::Stale;
            if (lost_dependencies_overflow)
                return ClosingClaim::EvidenceUnavailable;
            for (int i = 0; i < lost_dependencies.GetCount(); ++i)
                if (lost_dependencies[i] == target)
                    return ClosingClaim::EvidenceUnavailable;
            for (int i = 0; i < closing_entries.GetCount(); ++i)
                if (closing_entries[i].ref == target)
                    return ClosingClaim::AlreadyClosing;
            if (static_cast<uint32>(closing_entries.GetCount()) >= closing_capacity ||
                next_closing_serial == UINT64_MAX)
                return ClosingClaim::Capacity;

            try
            {
                closing_entries.Reserve(closing_entries.GetCount() + 1);
                ClosingEntry entry;
                entry.ref = target;
                entry.serial = next_closing_serial;
                if (closing_entries.Add(entry) < 0)
                    return ClosingClaim::Capacity;
            }
            catch (...)
            {
                return ClosingClaim::Capacity;
            }
            out_serial = next_closing_serial++;
            if (out_boundary_seq)
                *out_boundary_seq = mutation_seq;
            return ClosingClaim::Accepted;
        }

        /// 当前边变更序号（任何边的增删都会递增；受串行化边界保护）。
        uint64 MutationSequence() const noexcept
        {
            hgl::MutexLock lock(&serial);
            return mutation_seq;
        }

        /**
         * 安装「外部闭入探针」。
         *
         * 用途：身份已被份额注册表记为待交接、但退休簿尚未受理（域不匹配、容量耗尽
         * 等）期间，登记新依赖仍必须被拒。探针在 `ValidateEndpoints` 内持锁调用，
         * 实现必须无锁、无分配、只读，并保证其 `user` 活到卸载或图销毁。
         *
         * 同一张图可被多个资源类别共享，因此每个注册表各装一条；返回 false 表示
         * 无法登记探针（分配失败），调用方应按「准入无法证明关闭」fail-closed，
         * 不得当成安装成功。
         */
        bool AddExternalClosingProbe(ExternalClosingProbe probe, void *user) noexcept
        {
            if (!probe)
                return false;

            hgl::MutexLock lock(&serial);

            for (int i = 0; i < external_closing_probes.GetCount(); ++i)
                if (external_closing_probes[i].probe == probe &&
                    external_closing_probes[i].user == user)
                    return true;

            try
            {
                external_closing_probes.Reserve(external_closing_probes.GetCount() + 1);
            }
            catch (...)
            {
                return false;
            }

            ExternalClosingProbeEntry entry;
            entry.probe = probe;
            entry.user  = user;

            try
            {
                external_closing_probes.Add(entry);
            }
            catch (...)
            {
                return false;
            }

            return true;
        }

        /// 只撤销本次安装的那一条；其它注册表的探针保持不变。
        bool RemoveExternalClosingProbe(ExternalClosingProbe probe, void *user) noexcept
        {
            if (!probe)
                return false;

            hgl::MutexLock lock(&serial);

            for (int i = 0; i < external_closing_probes.GetCount(); ++i)
            {
                if (external_closing_probes[i].probe == probe &&
                    external_closing_probes[i].user == user)
                {
                    external_closing_probes.Delete(i, 1);
                    return true;
                }
            }

            return false;
        }

        /**
         * 取得（必要时创建）本图的寿命信标。
         *
         * 返回的强引用与租约持有的是同一个信标：图析构时把其中的指针置空，于是
         * 持有者能安全判定「图是否仍在世」，而不必依赖析构顺序。分配失败返回空
         * 指针（调用方须按「无法证明」处理，不得解引用图）。
         *
         * 创建在串行化边界内完成：租约与退休簿可能在不同线程首次索取信标，若不加锁
         * 会同时写同一个 `SharedPtr`（并发赋值不是原子的），既可能泄漏也可能让两个
         * 持有者看到不同的信标。
         */
        SharedPtr<ResourceDependencyGraphCookie> ShareLifetime() noexcept
        {
            hgl::MutexLock lock(&serial);

            if (!EnsureBeacon())
                return SharedPtr<ResourceDependencyGraphCookie>();

            return beacon;
        }

        /// 仅在真实退休或身份失效后撤销此份准入关闭。
        bool FinishClosing(const ResourceRef target, const uint64 claim_serial) noexcept
        {
            hgl::MutexLock lock(&serial);
            if (claim_serial == 0)
                return false;
            ResourceDomainInfo domain;
            if (!GetResourceDomainRegistry().Query(target.high, domain))
                return false;
            if (domain.state != ResourceDomainState::Closed)
            {
                if (domain.state != ResourceDomainState::Alive)
                    return false;
                const SharedPtr<ResourceAuthority> authority =
                    GetResourceAuthorityDirectory().Find(target.high);
                if (!authority || authority->Kind() != target.Kind() ||
                    authority->IsLiveRaw(target.low, target.high))
                    return false;
            }
            for (int i = 0; i < closing_entries.GetCount(); ++i)
            {
                if (closing_entries[i].ref == target && closing_entries[i].serial == claim_serial)
                {
                    closing_entries.Delete(i);
                    return true;
                }
            }
            return false;
        }

        bool SetClosingCapacityForTesting(const uint32 limit) noexcept
        {
            hgl::MutexLock lock(&serial);
            if (limit < static_cast<uint32>(closing_entries.GetCount()))
                return false;
            closing_capacity = limit;
            return true;
        }

        bool SetLostDependencyCapacityForTesting(const uint32 limit) noexcept
        {
            hgl::MutexLock lock(&serial);
            if (limit < static_cast<uint32>(lost_dependencies.GetCount()))
                return false;
            lost_dependency_capacity = limit;
            return true;
        }

        /**
         * 回收「已可证明无需再等」的准入关闭与丢失依赖记录（**不限所有者**）。
         *
         * 用于接管孤儿：退休簿先于请求消亡时，其准入关闭没人能完成；一旦权威证明
         * 身份失效或域已关闭，这条关闭就不再保护任何东西，留着只会让该身份（及其
         * 槽位）永久无法再作为依赖。仍在世或无法判定的记录一律保留（fail-closed）。
         *
         * @return 被回收的记录总数（关闭条目 + 丢失依赖）
         */
        uint32 ReclaimProvenDeadRecords() noexcept
        {
            hgl::MutexLock lock(&serial);

            uint32 removed = 0;

            for (int i = closing_entries.GetCount() - 1; i >= 0; --i)
            {
                if (!IsProvablyDead(closing_entries[i].ref))
                    continue;

                closing_entries.Delete(i);
                ++removed;
            }

            for (int i = lost_dependencies.GetCount() - 1; i >= 0; --i)
            {
                if (!IsProvablyDead(lost_dependencies[i]))
                    continue;

                lost_dependencies.Delete(i);
                ++removed;
            }

            return removed;
        }

        /**
         * 取某个被依赖方的身份级依赖快照（一次持锁内完成，零分配）。
         *
         * 目标结构无效时返回 `valid == false` 的空快照，调用方据此判 `InvalidTarget`。
         */
        DependencySet SnapshotDependents(const ResourceRef dependency) const noexcept
        {
            DependencySet out;

            if (!dependency.IsValid())
                return out;

            hgl::MutexLock lock(&serial);

            if (closed)
                return out;

            if (lost_dependencies_overflow)
                return out;
            for (int i = 0; i < lost_dependencies.GetCount(); ++i)
                if (lost_dependencies[i] == dependency)
                    return out;
            for (int i = 0; i < closing_entries.GetCount(); ++i)
                if (closing_entries[i].ref == dependency && closing_entries[i].evidence_lost)
                    return out;

            for (int i = 0; i < edges.GetCount(); ++i)
            {
                const Edge &edge = edges[i];

                if (edge.dependency != dependency)
                    continue;

                hgl::hash::FNV1aHasher64 hasher;
                hasher << edge.dependent.low << edge.dependent.high << edge.serial;

                ++out.count;
                out.fingerprint += static_cast<uint64>(hasher);
            }

            out.valid = true;
            return out;
        }

    public:

        /**
         * 测试专用故障注入：让**下一次经过该分配点**的请求失败（粘滞，传 false 恢复）。
         *
         * 前四个点对应本类四处真实分配：边表扩容、环检测暂存、反向索引、租约信标。
         * 第五个点 `query_growth` 对应反向查询为调用方输出数组预留容量这一步——
         * 有了它才能验证「预留失败时返回 -1 且不产生部分结果」这条契约。
         *
         * 注入只影响新登记/新查询，绝不能破坏已有边（`Rejected*` 计数递增、
         * `total_added` 与 `GetEdges()` 不变）。
         */
        void SetFaultInjectionForTesting(const bool edge_growth,
                                         const bool scratch_growth,
                                         const bool reverse_growth,
                                         const bool beacon_growth,
                                         const bool query_growth = false) noexcept
        {
            hgl::MutexLock lock(&serial);

            inject_edge_growth    = edge_growth;
            inject_scratch_growth = scratch_growth;
            inject_reverse_growth = reverse_growth;
            inject_beacon_growth  = beacon_growth;
            inject_query_growth   = query_growth;
        }

    public:

        /**
         * 登记一条「dependent 依赖 dependency」的边。
         *
         * 重复登记同一对端点视为**幂等成功**（不重复计数）——装配期可能被同一份
         * 内容触发多次，这里不应该逼调用方去重。
         *
         * @return false 时 `GetStats()` 的 `rejected_*` 指出原因
         */
        bool Add(const ResourceRef dependent,
                 const ResourceRef dependency,
                 const char *reason = nullptr) noexcept
        {
            hgl::MutexLock lock(&serial);
            return Register(dependent, dependency, reason, false) >= 0;
        }

        /**
         * 与 `Add` 相同，但在**同一串行化边界内**返回本次登记后的变更序号。
         *
         * 用途：并发边界验证与诊断。`Add` 返回后再调 `MutationSequence()` 是两次
         * 独立取锁，期间其他线程的边变更会插进来，调用方无法判断这次成功发生在
         * 某个边界之前还是之后。本入口把登记结果与序号放在同一次持锁中取得。
         *
         * 语义边界（不要当成操作线性化序号）：
         *   · 该序号是**边变更**计数。新建一条边会在同一临界区内把它 +1，所以
         *     `out_mutation_seq > boundary` 能证明「这条新边创建于 boundary 之后」。
         *   · 幂等成功（同一条边已存在）只是复用既有边，**不推进序号**；因此
         *     `out_mutation_seq <= boundary` 不能反证「调用发生在 boundary 之前」。
         *   · 本图的准入门排在幂等复用之前：身份进入 Closing 后，连既有边的重登记
         *     也会被拒（`rejected_closing`），所以受理关闭后不可能再出现成功登记。
         *
         * @return 与 `Add` 相同（幂等成功也算 true）
         */
        bool AddWithSequence(const ResourceRef dependent,
                             const ResourceRef dependency,
                             const char *reason,
                             uint64 &out_mutation_seq) noexcept
        {
            hgl::MutexLock lock(&serial);
            const int result = Register(dependent, dependency, reason, false);
            out_mutation_seq = mutation_seq;
            return result >= 0;
        }

        /**
         * 登记事务的依赖边**预检 + 容量预留**：一条边也不产生。
         *
         * `dependent` 允许是尚未提交的预留身份（它此刻还探不活），故只做结构、
         * 域、kind、策略校验；被依赖方必须已经身份级存活。整批要么全部通过，
         * 要么一条不动 —— 失败时对应 `rejected_*` 递增，调用方据此回滚整个登记。
         *
         * 通过后边表容量已按 `count` 一次性预留到位，`CommitEdgesForRegistration`
         * 期间不再扩容。
         */
        bool ReserveEdgesForRegistration(const ResourceRef dependent,
                                         const ResourceDependencySpec *specs,
                                         const uint32 count) noexcept
        {
            hgl::MutexLock lock(&serial);

            if (closed)
            {
                ++stats.rejected_closed;
                return false;
            }

            if (count == 0)
                return true;

            if (!specs)
            {
                ++stats.rejected_invalid;
                return false;
            }

            for (uint32 i = 0; i < count; ++i)
            {
                const EdgePrecheck precheck =
                    ValidateEndpoints(dependent, specs[i].dependency, true);

                if (precheck != EdgePrecheck::Ok)
                {
                    CountPrecheck(precheck);
                    return false;
                }

                // 本批边全部从 dependent 出发，能进入 dependent 的路径只可能来自
                // 既有边，故对既有图逐条做可达性检查即可覆盖整批的成环风险。
                switch (CheckCycle(specs[i].dependency, dependent))
                {
                    case CycleCheck::Cyclic:
                        ++stats.rejected_cycle;
                        return false;

                    case CycleCheck::AllocationFailed:
                        ++stats.rejected_allocation;
                        return false;

                    default:
                        break;
                }
            }

            if (!ReserveEdgeCapacityFor(count))
            {
                ++stats.rejected_allocation;
                return false;
            }

            return true;
        }

        /**
         * 提交已预留的登记边：**不分配**（边表与环检测暂存的容量都由预检阶段备好）。
         *
         * 同键边幂等复用。极端情况下追加仍失败时整批回滚，绝不留下半批边。
         *
         * 提交期复检（`rh2-dependency-admission`）：预检与提交之间存在窗口，被依赖方
         * 可能已失效、图可能已关闭、也可能多出了会成环的边。此刻 dependent 已提交，
         * 故按「已存在」重新逐条校验，任何一条不过就整批拒绝并计
         * `rejected_commit_revalidated`，一条边也不留。
         *
         * @return 实际登记的边数（含幂等复用）；-1 = 前提被破坏，已整批回滚
         */
        int CommitEdgesForRegistration(const ResourceRef dependent,
                                       const ResourceDependencySpec *specs,
                                       const uint32 count) noexcept
        {
            hgl::MutexLock lock(&serial);

            if (count == 0)
                return 0;

            if (!specs || closed || !dependent.IsValid())
            {
                ++stats.rejected_invalid;
                return -1;
            }

            for (uint32 i = 0; i < count; ++i)
            {
                const EdgePrecheck precheck =
                    ValidateEndpoints(dependent, specs[i].dependency, false);

                if (precheck != EdgePrecheck::Ok)
                {
                    CountPrecheck(precheck);
                    ++stats.rejected_commit_revalidated;
                    return -1;
                }

                switch (CheckCycle(specs[i].dependency, dependent))
                {
                    case CycleCheck::Cyclic:
                        ++stats.rejected_cycle;
                        ++stats.rejected_commit_revalidated;
                        return -1;

                    case CycleCheck::AllocationFailed:
                        ++stats.rejected_allocation;
                        ++stats.rejected_commit_revalidated;
                        return -1;

                    default:
                        break;
                }
            }

            const int base = edges.GetCount();
            uint64 added = 0;
            int installed = 0;

            for (uint32 i = 0; i < count; ++i)
            {
                if (FindEdge(dependent, specs[i].dependency, specs[i].reason))
                {
                    ++installed;
                    continue;
                }

                Edge edge;
                edge.dependent  = dependent;
                edge.dependency = specs[i].dependency;
                edge.reason     = specs[i].reason;
                edge.serial     = next_serial++;
                edge.manual     = true;
                edge.leases     = 0;

                const int index = edges.Add(edge);

                if (index < 0)
                {
                    while (edges.GetCount() > base)
                        edges.Delete(edges.GetCount() - 1);

                    stats.total_added -= added;
                    ++stats.rejected_allocation;
                    OnEdgesChanged();
                    return -1;
                }

                ++added;
                ++stats.total_added;
                ++installed;
            }

            if (added > 0)
                OnEdgesChanged();

            return installed;
        }

        /**
         * 登记（或复用）一条依赖边，并领取一个**字段级租约**。
         *
         * 与 `Add()` 的区别：租约由 `ResourceDependencyLease` 的持有者负责归还，
         * 归还一次计一次数；同一对端点的多条租约互不干扰，全部归还后（且没有
         * `Add()` 的手动登记）边才消失，卸载闸门随之放开。
         *
         * `out_lease` 必须当前不持有租约（先 `Release()` 或移动到别处），否则
         * 本次调用不做任何改动并计入 `rejected_lease_busy` —— 静默覆盖会丢一条
         * 依赖事实。
         *
         * @return false 时 `out_lease` 保持原状，`GetStats()` 的 `rejected_*` 指出原因
         */
        bool Acquire(const ResourceRef dependent,
                     const ResourceRef dependency,
                     const char *reason,
                     ResourceDependencyLease &out_lease) noexcept
        {
            hgl::MutexLock lock(&serial);

            if (out_lease.IsValid())
            {
                ++stats.rejected_lease_busy;
                return false;
            }

            // 信标是本类的第一处真实分配，放在登记之前：失败时图状态一字未动。
            if (!EnsureBeacon())
            {
                ++stats.rejected_allocation;
                return false;
            }

            const int index = Register(dependent, dependency, reason, true);
            if (index < 0)
                return false;

            const Edge &edge = edges[index];

            out_lease.beacon     = beacon;
            out_lease.graph      = this;
            out_lease.dependent  = edge.dependent;
            out_lease.dependency = edge.dependency;
            out_lease.reason     = edge.reason;
            out_lease.serial     = edge.serial;

            return true;
        }

        /**
         * 撤销一条手动登记（不存在返回 false）。
         *
         * 该边仍被租约持有时**不会**被摘掉：只取消手动登记并返回 false，计
         * `rejected_leased`。否则卸载闸门会在有人还在依赖它的时候假性放开。
         */
        bool Remove(const ResourceRef dependent, const ResourceRef dependency) noexcept
        {
            hgl::MutexLock lock(&serial);
            return RemoveAt(FindEdgeIndex(dependent, dependency));
        }

        /**
         * 按字段移除：同一对端点可以带多个 reason（例如同一模板对几何的
         * 「装配」与「碰撞」两条独立依赖），必须能各自归还，不能一刀切。
         */
        bool Remove(const ResourceRef dependent, const ResourceRef dependency,
                    const char *reason) noexcept
        {
            hgl::MutexLock lock(&serial);
            return RemoveAt(FindEdgeIndex(dependent, dependency, reason));
        }

        /// 该资源是否仍有依赖者（卸载闸门的判据）。
        bool HasDependents(const ResourceRef dependency) const noexcept
        {
            hgl::MutexLock lock(&serial);

            if (EnsureReverse())
                return FirstDependent(dependency) >= 0;

            return CountMatching(dependency, true) != 0;
        }

        /**
         * 依赖者条数（同一被依赖方上的多条字段级边分别计数）。
         *
         * 计数是「还剩几条依赖没归还」，卸载闸门只看这个数：手动登记与在世租约
         * 都算一条。
         */
        uint32 DependentCount(const ResourceRef dependency) const noexcept
        {
            hgl::MutexLock lock(&serial);
            return CountMatching(dependency, true);
        }

        /**
         * 列出依赖者（卸载被拒时可报告"是谁"）。按登记顺序，一条依赖一项。
         *
         * 先统计再预留，预留失败返回 -1 且 `out` 一字未动 —— 本函数在 `noexcept`
         * 里运行，不能让 `Add` 的分配失败变成 `terminate`。
         */
        int ListDependents(const ResourceRef dependency,
                           ValueArray<ResourceRef> &out) const noexcept
        {
            hgl::MutexLock lock(&serial);
            return ListMatching(dependency, true, out);
        }

        /// 正向列出：该资源依赖了谁（出边）。同样保证失败不产生部分结果。
        int ListDependencies(const ResourceRef dependent,
                             ValueArray<ResourceRef> &out) const noexcept
        {
            hgl::MutexLock lock(&serial);
            return ListMatching(dependent, false, out);
        }

        /// 该资源作为依赖方所持有的出边数（诊断：它依赖了别人多少）。
        uint32 DependencyCount(const ResourceRef dependent) const noexcept
        {
            hgl::MutexLock lock(&serial);
            return CountMatching(dependent, false);
        }

        /// 当前未归还的租约对象数（含边已被强制撤销、等待陈旧归还的租约）。
        uint32 LiveLeaseCount() const noexcept
        {
            hgl::MutexLock lock(&serial);
            return stats.lease_held;
        }

        /**
         * 仍指向某个域内资源、且**尚未归还**的租约条数（rh2-domain-close-leases）。
         *
         * 域关闭准入只关心在世边上的租约：边已被强制撤销的租约不再阻塞任何域的
         * 关闭（它们各自归还时计入 `stale_lease_releases`）。按边聚合，不按端点
         * 去重 —— 三条字段级租约就是三条待归还的事实。
         */
        uint32 LiveLeasesOnDomain(const uint64 domain) const noexcept
        {
            hgl::MutexLock lock(&serial);
            return LiveLeasesOnDomainImpl(domain);
        }

        /// 仍指向某个域内资源的依赖边条数（含手动登记，含在世租约）。
        uint32 DependentsOnDomain(const uint64 domain) const noexcept
        {
            hgl::MutexLock lock(&serial);
            return DependentsOnDomainImpl(domain);
        }

        /// 已持有 `Boundary` 时的同名入口：不再加锁（锁非递归）。
        uint32 LiveLeasesOnDomainUnderBoundary(const uint64 domain) const noexcept
        {
            return LiveLeasesOnDomainImpl(domain);
        }

        /// 已持有 `Boundary` 时的同名入口：不再加锁（锁非递归）。
        uint32 DependentsOnDomainUnderBoundary(const uint64 domain) const noexcept
        {
            return DependentsOnDomainImpl(domain);
        }

        /**
         * 域关闭后清理指向该域的全部入边，并回报被强行摘掉的在世租约。
         *
         * 关闭准入通过时 `out_stale_leases` 必须是 0 —— 非 0 就是「带着租约关掉了
         * 仍在被使用的域」的泄漏报告，而不是本函数的正常结果。手动登记的边不阻塞
         * 关闭（它属于依赖方的生命周期），但会在这里被归因地清掉。
         *
         * @return 移除的边条数
         */
        int RemoveAllAsDependencyOnDomain(const uint64 domain,
                                          uint32 *out_stale_leases = nullptr) noexcept
        {
            hgl::MutexLock lock(&serial);

            if (domain == 0)
                return 0;

            int    removed = 0;
            uint32 stale   = 0;

            for (int i = edges.GetCount() - 1; i >= 0; --i)
            {
                if (edges[i].dependency.high != domain)
                    continue;

                MarkClosingEvidenceLost(edges[i].dependency);
                stale += edges[i].leases;
                edges.Delete(i);
                ++removed;
            }

            if (removed > 0)
            {
                stats.total_removed += static_cast<uint64>(removed);
                OnEdgesChanged();
            }

            if (out_stale_leases)
                *out_stale_leases = stale;

            return removed;
        }

        /**
         * 资源被销毁时调用：移除它**作为依赖方**的全部出边。
         *
         * 只需要这一侧 —— 作为被依赖方仍有入边，说明卸载本该被拒（那是缺陷，
         * 不应该被这里的自动清理掩盖）。
         *
         * 这是强制路径：仍被租约持有的出边也会被摘掉，`out_stale_leases` 回报
         * 随之失效的租约条数（它们之后归还是空操作）。域/资源关闭前应先把租约
         * 归还干净，否则这里的数字就是泄漏报告。
         */
        int RemoveAllAsDependent(const ResourceRef dependent,
                                 uint32 *out_stale_leases = nullptr) noexcept
        {
            hgl::MutexLock lock(&serial);

            int removed = 0;
            uint32 stale = 0;

            for (int i = edges.GetCount() - 1; i >= 0; --i)
            {
                if (edges[i].dependent != dependent)
                    continue;

                if (edges[i].leases != 0)
                    MarkClosingEvidenceLost(edges[i].dependency);
                stale += edges[i].leases;
                edges.Delete(i);
                ++removed;
            }

            if (removed > 0)
            {
                stats.total_removed += static_cast<uint64>(removed);
                OnEdgesChanged();
            }

            if (out_stale_leases)
                *out_stale_leases = stale;

            return removed;
        }

        /// 强制移除某资源的全部入边（只允许在已证明无人使用时的关闭路径调用）。
        int RemoveAllAsDependency(const ResourceRef dependency,
                                  uint32 *out_stale_leases = nullptr) noexcept
        {
            hgl::MutexLock lock(&serial);

            int removed = 0;
            uint32 stale = 0;

            for (int i = edges.GetCount() - 1; i >= 0; --i)
            {
                if (edges[i].dependency != dependency)
                    continue;

                MarkClosingEvidenceLost(edges[i].dependency);
                stale += edges[i].leases;
                edges.Delete(i);
                ++removed;
            }

            if (removed > 0)
            {
                stats.total_removed += static_cast<uint64>(removed);
                OnEdgesChanged();
            }

            if (out_stale_leases)
                *out_stale_leases = stale;

            return removed;
        }

        /**
         * 设备重建 / 上下文关闭：丢弃全部边并拒绝后续登记。
         *
         * 在世租约随之变陈旧：`lease_held` **不**清零（租约对象还活着），
         * 等它们各自归还时计入 `stale_lease_releases` 并逐条减回。关闭前应先
         * 归还租约，剩下的差值就是没还的。
         *
         * 这是**强制**路径，只用于设备丢失 / 析构这类「已经没有正常生命周期可言」
         * 的场合；当场被摘掉的在世租约条数记入 `forced_teardown_leases`，让泄漏
         * 可归因。正常卸载一律走 `TryCloseAdmitted`。
         */
        void Close() noexcept
        {
            hgl::MutexLock lock(&serial);
            stats.forced_teardown_leases += LeasesOnEdges();
            CloseUnlocked();
        }

        bool IsClosed() const noexcept
        {
            hgl::MutexLock lock(&serial);
            return closed;
        }

        /// 仅清空边，不关闭（重新装配场景）。租约陈旧化的处理同 Close。
        void Clear() noexcept
        {
            hgl::MutexLock lock(&serial);
            stats.forced_teardown_leases += LeasesOnEdges();
            ClearUnlocked();
        }

        /**
         * 准入式关闭：**仍有依赖边或在世租约对象**时拒绝且一字不动（计 `rejected_close_busy`）。
         *
         * 「先 Clear 再 Close」不能绕过关闭准入 —— `Clear()` 只摘边，`lease_held`
         * 仍在，本函数同时看边数与租约对象数，所以清空之后照样拒绝。
         *
         * @return true = 已关闭；false = 被拒，图状态与统计（除拒绝计数）不变
         */
        bool TryCloseAdmitted(uint32 *out_edges = nullptr,
                              uint32 *out_live_leases = nullptr) noexcept
        {
            hgl::MutexLock lock(&serial);

            const uint32 edge_count = static_cast<uint32>(edges.GetCount());
            const uint32 held       = stats.lease_held;

            if (out_edges)
                *out_edges = edge_count;

            if (out_live_leases)
                *out_live_leases = held;

            if (edge_count != 0 || held != 0)
            {
                ++stats.rejected_close_busy;
                return false;
            }

            CloseUnlocked();
            return true;
        }

        /// 准入式清空：仍有在世租约对象时拒绝且一字不动（计 `rejected_close_busy`）。
        bool TryClearAdmitted(uint32 *out_live_leases = nullptr) noexcept
        {
            hgl::MutexLock lock(&serial);

            const uint32 held = stats.lease_held;

            if (out_live_leases)
                *out_live_leases = held;

            if (held != 0)
            {
                ++stats.rejected_close_busy;
                return false;
            }

            ClearUnlocked();
            return true;
        }

        const ValueArray<Edge> &GetEdges() const noexcept { return edges; }

        Stats GetStats() const noexcept
        {
            hgl::MutexLock lock(&serial);

            Stats snapshot = stats;
            snapshot.edge_count = static_cast<uint32>(edges.GetCount());
            snapshot.closing_count = static_cast<uint32>(closing_entries.GetCount());
            snapshot.closing_unknown = 0;
            snapshot.lost_dependencies = static_cast<uint32>(lost_dependencies.GetCount());
            snapshot.lost_dependencies_overflow = lost_dependencies_overflow;
            for (int i = 0; i < closing_entries.GetCount(); ++i)
                if (closing_entries[i].evidence_lost)
                    ++snapshot.closing_unknown;
            return snapshot;
        }

    private:

        friend class ResourceDependencyLease;

        /// 以下 `*Impl` / `*Unlocked` 一律**不加锁**：只由已持锁的公开入口调用。

        uint32 LiveLeasesOnDomainImpl(const uint64 domain) const noexcept
        {
            if (domain == 0)
                return 0;

            uint32 count = 0;

            for (int i = 0; i < edges.GetCount(); ++i)
            {
                if (edges[i].dependency.high == domain)
                    count += edges[i].leases;
            }

            return count;
        }

        uint32 DependentsOnDomainImpl(const uint64 domain) const noexcept
        {
            if (domain == 0)
                return 0;

            uint32 count = 0;

            for (int i = 0; i < edges.GetCount(); ++i)
            {
                if (edges[i].dependency.high == domain)
                    ++count;
            }

            return count;
        }

        /// 当前挂在边上的在世租约总数（不含已被摘掉边、等待陈旧归还的那些）。
        uint32 LeasesOnEdges() const noexcept
        {
            uint32 total = 0;

            for (int i = 0; i < edges.GetCount(); ++i)
                total += edges[i].leases;

            return total;
        }

        /// 权威证明某身份已不可能再复活（域已关闭，或活着但句柄已失效）。
        bool IsProvablyDead(const ResourceRef ref) const noexcept
        {
            ResourceDomainInfo domain;
            if (!GetResourceDomainRegistry().Query(ref.high, domain))
                return false;

            if (domain.state == ResourceDomainState::Closed)
                return true;

            if (domain.state != ResourceDomainState::Alive)
                return false;

            const SharedPtr<ResourceAuthority> authority =
                GetResourceAuthorityDirectory().Find(ref.high);

            return authority && authority->Kind() == ref.Kind() &&
                   !authority->IsLiveRaw(ref.low, ref.high);
        }

        void MarkClosingEvidenceLost(const ResourceRef dependency) noexcept
        {
            for (int i = 0; i < closing_entries.GetCount(); ++i)
                if (closing_entries[i].ref == dependency)
                {
                    closing_entries[i].evidence_lost = true;
                    return;
                }

            if (lost_dependencies_overflow)
                return;
            for (int i = 0; i < lost_dependencies.GetCount(); ++i)
                if (lost_dependencies[i] == dependency)
                    return;

            if (static_cast<uint32>(lost_dependencies.GetCount()) >= lost_dependency_capacity)
            {
                for (int i = lost_dependencies.GetCount() - 1; i >= 0; --i)
                    if (IsProvablyDead(lost_dependencies[i]))
                        lost_dependencies.Delete(i);
            }
            if (static_cast<uint32>(lost_dependencies.GetCount()) >= lost_dependency_capacity)
            {
                lost_dependencies_overflow = true;
                return;
            }
            try
            {
                if (lost_dependencies.Add(dependency) < 0)
                    lost_dependencies_overflow = true;
            }
            catch (...)
            {
                lost_dependencies_overflow = true;
            }
        }

        void ClearUnlocked() noexcept
        {
            for (int i = 0; i < edges.GetCount(); ++i)
                MarkClosingEvidenceLost(edges[i].dependency);
            edges.Clear();
            stats.edge_count = 0;
            OnEdgesChanged();
        }

        void CloseUnlocked() noexcept
        {
            ClearUnlocked();
            closed = true;
        }

        /**
         * 建边的唯一实现（手动登记与租约共用）。
         *
         * @return 边下标；-1 = 合法性拒绝（已计入对应 `rejected_*`）；
         *         -2 = 分配失败（既有状态一字未动，计入 `rejected_allocation`）
         */
        int Register(const ResourceRef dependent, const ResourceRef dependency,
                     const char *reason, const bool leased) noexcept
        {
            const EdgePrecheck precheck = ValidateEndpoints(dependent, dependency, false);

            if (precheck != EdgePrecheck::Ok)
            {
                CountPrecheck(precheck);
                return -1;
            }

            // 幂等：同一 (dependent, dependency, reason) 只记一次；租约复用同一条边。
            if (const Edge *existing = FindEdge(dependent, dependency, reason))
                return ReuseEdge(existing, leased);

            // 成环检查：dependency 是否（间接）依赖 dependent。
            switch (CheckCycle(dependency, dependent))
            {
                case CycleCheck::Cyclic:
                    ++stats.rejected_cycle;
                    return -1;

                case CycleCheck::AllocationFailed:
                    ++stats.rejected_allocation;
                    return -1;

                default:
                    break;
            }

            // 先预留：扩容失败时不得留下「部分添加」的边或计数。
            if (!ReserveEdgeCapacity())
            {
                ++stats.rejected_allocation;
                return -1;
            }

            Edge edge;
            edge.dependent  = dependent;
            edge.dependency = dependency;
            edge.reason     = reason;
            edge.serial     = next_serial++;
            edge.manual     = !leased;
            edge.leases     = leased ? 1u : 0u;

            const int index = edges.Add(edge);
            if (index < 0)
            {
                // 预留成功后仍失败：按分配失败处理，不留计数。
                ++stats.rejected_allocation;
                return -2;
            }

            ++stats.total_added;

            if (leased)
            {
                ++stats.total_leased;
                ++stats.lease_held;
            }

            OnEdgesChanged();

            return index;
        }

        /**
         * 复用已有同键边。
         *
         * 租约复用要再计一次数；手动登记命中一条只有租约的边时补上 `manual` 标记，
         * 这样后续 `Remove` 只取消手动登记，不会摘走仍有人持有的边。原本就带手动
         * 登记的边两种来源各自独立，撤销其中一条不影响另一条。
         */
        int ReuseEdge(const Edge *existing, const bool leased) noexcept
        {
            const int index = static_cast<int>(existing - edges.GetData());

            if (leased)
            {
                ++edges[index].leases;
                ++stats.total_leased;
                ++stats.lease_held;
            }
            else
            {
                edges[index].manual = true;
            }

            return index;
        }

        /// 首次发放租约前创建存活信标；失败不改动任何已有状态。
        bool EnsureBeacon() noexcept
        {
            if (beacon)
                return true;

            if (inject_beacon_growth)
                return false;

            try
            {
                beacon = SharedPtr<ResourceDependencyGraphCookie>(
                    new ResourceDependencyGraphCookie(*this));

                if (beacon.valid())
                    return true;

                beacon = nullptr;
                return false;
            }
            catch (...)
            {
                beacon = nullptr;
                return false;
            }
        }

        /// 结构性变更：递增失效序号（反向索引据此重建）并同步对外报告的边数。
        void OnEdgesChanged() noexcept
        {
            ++mutation_seq;
            stats.edge_count = static_cast<uint32>(edges.GetCount());
        }

        /// 撤销一条手动登记；仍被租约持有时原样不动，只计 `rejected_leased` 并返回 false。
        bool RemoveAt(const int index) noexcept
        {
            if (index < 0 || index >= edges.GetCount())
                return false;

            if (edges[index].leases > 0)
            {
                // 手动登记这个来源不能因此丢失：边此刻被租约撑着，等租约归还后
                // 调用方仍可再撤销一次把它真正删掉。
                ++stats.rejected_leased;
                return false;
            }

            edges.Delete(index);

            ++stats.total_removed;
            OnEdgesChanged();

            return true;
        }

        /**
         * 归还一条租约（只由 `ResourceDependencyLease` 调用）。
         *
         * 命中在世边且序号一致才算有效归还；否则计 `stale_lease_releases`
         * （边已被强制撤销 / 图已清空 / 序号不符）。两种情况都要把 `lease_held`
         * 减一 —— 此刻确实少了一个在世租约对象。
         */
        bool ReturnLease(const ResourceRef dependent, const ResourceRef dependency,
                         const char *reason, const uint64 serial) noexcept
        {
            hgl::MutexLock lock(&this->serial);

            if (stats.lease_held > 0)
                --stats.lease_held;

            const int index = FindEdgeIndex(dependent, dependency, reason);

            if (index < 0 || edges[index].serial != serial || edges[index].leases == 0)
            {
                ++stats.stale_lease_releases;
                return false;
            }

            --edges[index].leases;
            ++stats.total_lease_returned;

            // 租约全部归还且没有手动登记：这条字段级依赖到此结束。
            if (edges[index].leases == 0 && !edges[index].manual)
            {
                edges.Delete(index);
                ++stats.total_removed;
                OnEdgesChanged();
            }

            return true;
        }

        /// 租约的边是否仍在世（同序号）。
        bool IsLeaseEdgeAlive(const ResourceRef dependent, const ResourceRef dependency,
                              const char *reason, const uint64 serial) const noexcept
        {
            hgl::MutexLock lock(&this->serial);

            const int index = FindEdgeIndex(dependent, dependency, reason);
            return index >= 0 && edges[index].serial == serial && edges[index].leases > 0;
        }

        // ── 反向索引（派生缓存，永不作为权威）──────────────────────────────
        //
        // 权威只有 `edges`。索引按 `dependency` 分桶链住边下标；任何结构性变更
        // 只递增 `mutation_seq`，下次查询惰性重建。分配失败就退回线性扫描 ——
        // 反向查询因此永不「因为内存不够而失败」，也就不会出现缓存与权威分叉。

        static uint32 BucketOf(const ResourceRef &ref) noexcept
        {
            hgl::hash::FNV1aHasher64 hasher;
            hasher << ref.low << ref.high;

            uint64 hash = hasher;
            hash >>= 32;   // 低位被 index 字段占据，高位才随 owner 变化

            return static_cast<uint32>(hash & (kReverseBucketCount - 1));
        }

        /// 索引可用返回 true；重建失败返回 false（本次查询退回线性扫描）。
        bool EnsureReverse() const noexcept
        {
            if (rev_ready && rev_built_seq == mutation_seq)
                return true;

            if (inject_reverse_growth)
            {
                rev_ready = false;
                ++stats.reverse_rebuild_failed;
                return false;
            }

            const int count = edges.GetCount();

            try
            {
                rev_head.Resize(kReverseBucketCount);
                rev_link.Resize(count);
            }
            catch (...)
            {
                rev_ready = false;
                ++stats.reverse_rebuild_failed;
                return false;
            }

            // 倒序压头：链内自然按登记顺序（边下标递增）排列。
            for (uint32 b = 0; b < kReverseBucketCount; ++b)
                rev_head[b] = 0;

            for (int i = count - 1; i >= 0; --i)
            {
                const uint32 bucket = BucketOf(edges[i].dependency);

                rev_link[i].edge = static_cast<uint32>(i);
                rev_link[i].next = rev_head[bucket];
                rev_head[bucket] = static_cast<uint32>(i + 1);
            }

            rev_built_seq = mutation_seq;
            rev_ready     = true;

            ++stats.reverse_rebuilds;

            return true;
        }

        /// 首个命中边下标（调用前必须 EnsureReverse 成功）。
        int FirstDependent(const ResourceRef &dependency) const noexcept
        {
            for (uint32 slot = rev_head[BucketOf(dependency)]; slot != 0; )
            {
                const int e = static_cast<int>(slot) - 1;
                if (edges[e].dependency == dependency)
                    return e;
                slot = rev_link[e].next;
            }

            return -1;
        }

        /// 同桶链上的下一个命中边下标，无则 -1。
        int NextDependent(const ResourceRef &dependency, const int current) const noexcept
        {
            for (uint32 slot = rev_link[current].next; slot != 0; )
            {
                const int e = static_cast<int>(slot) - 1;
                if (edges[e].dependency == dependency)
                    return e;
                slot = rev_link[e].next;
            }

            return -1;
        }

        /// 计数：反向索引可用则走索引，否则扫描。
        uint32 CountMatching(const ResourceRef &key, const bool reverse) const noexcept
        {
            if (reverse && EnsureReverse())
            {
                uint32 count = 0;
                for (int e = FirstDependent(key); e >= 0; e = NextDependent(key, e))
                    ++count;
                return count;
            }

            uint32 count = 0;

            for (int i = 0; i < edges.GetCount(); ++i)
                if ((reverse ? edges[i].dependency : edges[i].dependent) == key)
                    ++count;

            return count;
        }

        /**
         * 先数后填：预留失败返回 -1 且 `out` 一字未动。
         *
         * `reverse` 为 true 收集入边（谁依赖 key），为 false 收集出边。
         */
        int ListMatching(const ResourceRef &key, const bool reverse,
                         ValueArray<ResourceRef> &out) const noexcept
        {
            const int total = static_cast<int>(CountMatching(key, reverse));
            if (total <= 0)
                return 0;

            if (inject_query_growth)
            {
                ++stats.query_failed_allocation;
                return -1;
            }

            try
            {
                out.Reserve(out.GetCount() + total);
            }
            catch (...)
            {
                ++stats.query_failed_allocation;
                return -1;
            }

            const bool use_index = reverse && rev_ready && rev_built_seq == mutation_seq;

            int added = 0;

            if (use_index)
            {
                for (int e = FirstDependent(key); e >= 0; e = NextDependent(key, e))
                {
                    out.Add(edges[e].dependent);
                    ++added;
                }

                return added;
            }

            for (int i = 0; i < edges.GetCount(); ++i)
            {
                if ((reverse ? edges[i].dependency : edges[i].dependent) != key)
                    continue;

                out.Add(reverse ? edges[i].dependent : edges[i].dependency);
                ++added;
            }

            return added;
        }

        int FindEdgeIndex(const ResourceRef dependent,
                          const ResourceRef dependency) const noexcept
        {
            for (int i = 0; i < edges.GetCount(); ++i)
                if (edges[i].dependent == dependent && edges[i].dependency == dependency)
                    return i;

            return -1;
        }

        /// 字段级查找：reason 必须完全相同（包含 nullptr 与同一字面量）。
        int FindEdgeIndex(const ResourceRef dependent,
                          const ResourceRef dependency,
                          const char *reason) const noexcept
        {
            for (int i = 0; i < edges.GetCount(); ++i)
                if (edges[i].dependent == dependent
                    && edges[i].dependency == dependency
                    && SameReason(edges[i].reason, reason))
                    return i;

            return -1;
        }

        static bool SameReason(const char *a, const char *b) noexcept
        {
            if (a == b)
                return true;

            if (!a || !b)
                return false;

            while (*a && *b)
            {
                if (*a != *b)
                    return false;

                ++a;
                ++b;
            }

            return *a == *b;
        }

        const Edge *FindEdge(const ResourceRef dependent,
                             const ResourceRef dependency) const noexcept
        {
            const int index = FindEdgeIndex(dependent, dependency);
            return index < 0 ? nullptr : &edges[index];
        }

        const Edge *FindEdge(const ResourceRef dependent,
                             const ResourceRef dependency,
                             const char *reason) const noexcept
        {
            const int index = FindEdgeIndex(dependent, dependency, reason);
            return index < 0 ? nullptr : &edges[index];
        }

        /// 端点必须**身份级**存活：域 Alive 不够，具体槽位/代际也必须还在。
        /// 只查域的旧实现会接受任意伪造/陈旧句柄，等于给一个不存在的对象登记依赖。
        static bool DependentExists(const ResourceRef ref) noexcept
        {
            if (!GetResourceDomainRegistry().IsAlive(ref.high))
                return false;

            const SharedPtr<ResourceAuthority> authority =
                GetResourceAuthorityDirectory().Find(ref.high);

            if (!authority)
                return false;

            return authority->PeekRaw(ref.low, ref.high) != nullptr;
        }

        /**
         * 跨设备/跨 world 的策略兼容性。
         *
         * 跨 kind/domain 是**合法**的（模板域依赖几何域是常态）；拒绝的是
         * 设备或世界语义不一致的边 —— 那样的依赖永远不可能在同一时刻被满足。
         */
        static bool PolicyCompatible(const ResourceDomainInfo &a,
                                     const ResourceDomainInfo &b) noexcept
        {
            if (a.policy == ResourceDomainPolicy::Invalid
                || b.policy == ResourceDomainPolicy::Invalid)
                return false;

            const bool a_device = a.policy != ResourceDomainPolicy::CpuOnly;
            const bool b_device = b.policy != ResourceDomainPolicy::CpuOnly;

            if (a_device && b_device)
            {
                if (a.device_generation != b.device_generation)
                    return false;

                if (a.context_id != b.context_id)
                    return false;
            }

            // 世界绑定域之间的边必须同世界；设备级共享域（world_id == 0）可跨世界。
            if (a.policy == ResourceDomainPolicy::WorldBound
                && b.policy == ResourceDomainPolicy::WorldBound
                && a.world_id != b.world_id)
                return false;

            return true;
        }

        /**
         * 端点合法性预检：`Register` 与登记事务的边预留共用同一套判据与顺序，
         * 避免两条路径对「什么算一条合法边」产生分歧。
         *
         * `dependent_pending` 为真时跳过依赖方的身份级探活 —— 它还在预留态，
         * 此刻本就探不活；结构、域、kind、策略仍逐项校验。被依赖方永远必须探活。
         */
        EdgePrecheck ValidateEndpoints(const ResourceRef dependent,
                                       const ResourceRef dependency,
                                       const bool dependent_pending) const noexcept
        {
            if (closed)
                return EdgePrecheck::Closed;

            if (!dependent.IsValid() || !dependency.IsValid()
                || dependent.Generation() == 0 || dependency.Generation() == 0)
                return EdgePrecheck::Invalid;

            if (dependent == dependency)
                return EdgePrecheck::Self;

            // 未知 kind（不在已定义枚举区间）无法被任何解析器还原，先挡掉。
            if (!dependent.HasDefinedKind() || !dependency.HasDefinedKind())
                return EdgePrecheck::Kind;

            for (int i = 0; i < closing_entries.GetCount(); ++i)
                if (closing_entries[i].ref == dependency || closing_entries[i].ref == dependent)
                    return EdgePrecheck::Closing;

            // 退休簿尚未受理、但身份已被份额注册表记为待交接：同样必须关闭准入，
            // 否则「最后一份已归还」之后仍能挂上新的依赖者。图可能被多个资源类别
            // 共享，每条探针都要问一次；任何一条报告待交接即拒绝。
            for (int i = 0; i < external_closing_probes.GetCount(); ++i)
            {
                const ExternalClosingProbeEntry &entry = external_closing_probes[i];

                if (entry.probe &&
                    (entry.probe(entry.user, dependent) ||
                     entry.probe(entry.user, dependency)))
                    return EdgePrecheck::Closing;
            }

            // 先按句柄自带的域 id 取域，再校验句柄自称的 kind 与域一致：不一致就是
            // 拿错了域的句柄。这一步必须在探活之前——探活本身是按 kind 路由的，
            // 用一个伪造的 kind 去探活只会得到「不存在」，把误用报成资源已死。
            ResourceDomainInfo dependent_domain;
            ResourceDomainInfo dependency_domain;

            if (!GetResourceDomainRegistry().Query(dependent.high, dependent_domain)
                || !GetResourceDomainRegistry().Query(dependency.high, dependency_domain))
                return EdgePrecheck::Dead;

            if (dependent.Kind() != dependent_domain.kind
                || dependency.Kind() != dependency_domain.kind)
                return EdgePrecheck::Kind;

            if (!dependent_pending && !DependentExists(dependent))
                return EdgePrecheck::Dead;

            if (!DependentExists(dependency))
                return EdgePrecheck::Dead;

            if (!PolicyCompatible(dependent_domain, dependency_domain))
                return EdgePrecheck::Policy;

            return EdgePrecheck::Ok;
        }

        void CountPrecheck(const EdgePrecheck precheck) noexcept
        {
            switch (precheck)
            {
                case EdgePrecheck::Closed:  ++stats.rejected_closed;  break;
                case EdgePrecheck::Invalid: ++stats.rejected_invalid; break;
                case EdgePrecheck::Self:    ++stats.rejected_self;    break;
                case EdgePrecheck::Kind:    ++stats.rejected_kind;    break;
                case EdgePrecheck::Dead:    ++stats.rejected_dead;    break;
                case EdgePrecheck::Policy:  ++stats.rejected_policy;  break;
                case EdgePrecheck::Closing: ++stats.rejected_closing; break;
                default: break;
            }
        }

        /// 先预留 count 条边容量；失败返回 false，调用方不得改动任何状态。
        bool ReserveEdgeCapacityFor(const uint32 count) noexcept
        {
            if (count == 0)
                return true;

            if (inject_edge_growth)
                return false;

            try
            {
                edges.Reserve(edges.GetCount() + static_cast<int>(count));
                return true;
            }
            catch (...)
            {
                return false;
            }
        }

        /// 先预留一条边容量；失败返回 false，调用方不得改动任何状态。
        bool ReserveEdgeCapacity() noexcept
        {
            return ReserveEdgeCapacityFor(1);
        }

        /**
         * `from` 是否（沿出边，间接）可到达 `target`。
         *
         * 显式栈 + 已访问表，无递归深度风险。暂存一次性预留到位：每个节点最多
         * 被标记一次、每条边最多被压栈一次，故 `边数 * 2 + 4` 是两项各自的上界。
         * 预留成功后遍历期间不再分配，函数被包在 `try` 里，失败只回报
         * `AllocationFailed`，调用方据此计 `rejected_allocation`，已有边不受影响。
         */
        CycleCheck CheckCycle(const ResourceRef from, const ResourceRef target) const noexcept
        {
            if (from == target)
                return CycleCheck::Cyclic;

            if (inject_scratch_growth)
                return CycleCheck::AllocationFailed;

            const int bound = edges.GetCount() * 2 + 4;

            try
            {
                pending_scratch.Reserve(bound);
                visited_scratch.Reserve(bound);

                pending_scratch.Clear();
                visited_scratch.Clear();

                pending_scratch.Add(from);

                while (!pending_scratch.IsEmpty())
                {
                    // 只删尾元素，不产生搬移。
                    const int last = pending_scratch.GetCount() - 1;
                    const ResourceRef current = pending_scratch[last];
                    pending_scratch.Delete(last);

                    if (current == target)
                        return CycleCheck::Cyclic;

                    bool seen = false;
                    for (int i = 0; i < visited_scratch.GetCount(); ++i)
                        if (visited_scratch[i] == current)
                        {
                            seen = true;
                            break;
                        }

                    if (seen)
                        continue;

                    visited_scratch.Add(current);

                    for (int i = 0; i < edges.GetCount(); ++i)
                        if (edges[i].dependent == current)
                            pending_scratch.Add(edges[i].dependency);
                }
            }
            catch (...)
            {
                return CycleCheck::AllocationFailed;
            }

            return CycleCheck::NotCyclic;
        }
    };

    // ── 租约的实现体（必须等图定义完整）────────────────────────────────────

    inline ResourceDependencyLease::ResourceDependencyLease(ResourceDependencyLease &&rhs) noexcept
    {
        beacon     = rhs.beacon;
        graph      = rhs.graph;
        dependent  = rhs.dependent;
        dependency = rhs.dependency;
        reason     = rhs.reason;
        serial     = rhs.serial;

        // 移走后源对象不再持有，析构时不会重复归还。
        rhs.graph  = nullptr;
        rhs.beacon = nullptr;
        rhs.reason = nullptr;
        rhs.serial = 0;
        rhs.dependent = ResourceRef();
        rhs.dependency = ResourceRef();
    }

    inline ResourceDependencyLease &ResourceDependencyLease::operator=(
        ResourceDependencyLease &&rhs) noexcept
    {
        if (this == &rhs)
            return *this;

        // 先归还自己原来那条，再接管对方的，否则一次覆盖就丢一条依赖事实。
        Release();

        beacon     = rhs.beacon;
        graph      = rhs.graph;
        dependent  = rhs.dependent;
        dependency = rhs.dependency;
        reason     = rhs.reason;
        serial     = rhs.serial;

        rhs.graph  = nullptr;
        rhs.beacon = nullptr;
        rhs.reason = nullptr;
        rhs.serial = 0;
        rhs.dependent = ResourceRef();
        rhs.dependency = ResourceRef();

        return *this;
    }

    inline ResourceDependencyLease::~ResourceDependencyLease()
    {
        Release();
    }

    /**
     * 归还：在寿命门内确认图还在并调用它。
     *
     * 本地记录先摘除，因此重复归还、以及在 `noexcept` 析构里被调用，都不
     * 可能二次减计数。图析构与归还是互斥的：析构会等在途归还退出后才继续，
     * 析构先完成时归还只看到空图。
     *
     * @return true 表示确实从一条在世边上减了计数
     */
    inline bool ResourceDependencyLease::Release() noexcept
    {
        if (graph == nullptr)
            return false;

        const ResourceRef held_dependent  = dependent;
        const ResourceRef held_dependency = dependency;
        const char       *held_reason     = reason;
        const uint64      held_serial     = serial;

        // 先摘除本地记录：下面的调用无论成功与否都不会让本对象再次归还。
        graph      = nullptr;
        reason     = nullptr;
        serial     = 0;
        dependent  = ResourceRef();
        dependency = ResourceRef();

        bool released = false;

        {
            // 作用域内阻止图析构；图已析构时 Get() 为空，不做任何调用。
            ResourceDependencyGraphCallScope scope(beacon);

            if (ResourceDependencyGraph *owner = scope.Get())
                released = owner->ReturnLease(held_dependent, held_dependency,
                                              held_reason, held_serial);
        }

        // 门已释放：清空信标强引用不会「持锁销毁互斥量」。
        beacon = nullptr;

        return released;
    }

    /// 边的身份由序号确定：同端点同 reason 但被撤销重建过，也不算同一条边。
    inline bool ResourceDependencyLease::IsEdgeAlive() const noexcept
    {
        if (graph == nullptr)
            return false;

        ResourceDependencyGraphCallScope scope(beacon);

        ResourceDependencyGraph *owner = scope.Get();
        if (owner == nullptr)
            return false;

        return owner->IsLeaseEdgeAlive(dependent, dependency, reason, serial);
    }

    namespace dependency_census
    {
        // 定义放在图这一侧：槽表头文件只声明接口，不为「谁依赖本域」付出编译代价。
        // 未包含本头文件就调用 `TryClose(graph, ...)` 会得到未解析符号（见声明处说明）。

        inline uint32 LiveLeasesOnDomain(const ResourceDependencyGraph *graph,
                                         const uint64 domain) noexcept
        {
            return graph ? graph->LiveLeasesOnDomain(domain) : 0u;
        }

        inline uint32 IncomingEdgesOnDomain(const ResourceDependencyGraph *graph,
                                            const uint64 domain) noexcept
        {
            return graph ? graph->DependentsOnDomain(domain) : 0u;
        }

        inline uint32 LiveLeasesOnDomainUnderBoundary(const ResourceDependencyGraph *graph,
                                                      const uint64 domain) noexcept
        {
            return graph ? graph->LiveLeasesOnDomainUnderBoundary(domain) : 0u;
        }

        inline uint32 IncomingEdgesOnDomainUnderBoundary(const ResourceDependencyGraph *graph,
                                                         const uint64 domain) noexcept
        {
            return graph ? graph->DependentsOnDomainUnderBoundary(domain) : 0u;
        }

        inline void EnterBoundary(const ResourceDependencyGraph *graph) noexcept
        {
            if (graph)
                graph->LockBoundary();
        }

        inline void LeaveBoundary(const ResourceDependencyGraph *graph) noexcept
        {
            if (graph)
                graph->UnlockBoundary();
        }
    }
}//namespace hgl
