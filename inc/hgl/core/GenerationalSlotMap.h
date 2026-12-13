#pragma once

/**
 * GenerationalSlotMap —— 代际槽位表：`ResourceHandle` 的**唯一**安全解析后端。
 *
 * 职责刻意做窄（不掺业务、不碰 GPU、不做延迟释放）：
 *   BindDomain 绑定本表所属的注册域（分配前、一次性）
 *   Acquire    分配槽位并给出句柄（代际 +1）
 *   TryBorrow  安全解引用入口（RAII 租约）：任何一项不匹配就拒绝并计数；
 *              租约期间载荷不得被物理回收，恰好归还一次
 *   PeekForDiagnostics / ResourceControlStore::PeekUnleased
 *              无租约裸指针的**唯一**入口：每次调用计入 GetUnleasedPeekCount()，
 *              供逐表归因；不得跨帧/跨回收点持有
 *   IsAlive    只判存活，不交裸指针
 *   Release    让句柄立即失效并把槽位交回空闲表（载荷由调用方处置）
 *
 * 存储位置（rh1-control-store）：控制块与索引已搬进独立的
 * `ResourceControlStore`，由 `SharedPtr` 管理。本类只是**门面**：
 *
 *   · 槽表持有一份强引用；
 *   · 借用租约（`ResourceBorrow`）持有另一份；
 *   · 所有者析构后控制块仍活着，直到最后一个借用归还 —— 归还不再触碰
 *     已销毁的槽表对象。
 *
 * 为什么必须绑定域：`(kind, index, generation)` 在两个同类型注册表之间可以完全
 * 相同。没有域身份时，跨表持有的旧句柄会静默命中别人的对象（R0 审计结论）。
 * 未绑定域的表**拒绝分配**（fail-closed），不给出任何可以被别人猜中的身份。
 *
 * 为什么 Release 不 delete 载荷：资源可能仍被已提交但未完成的 GPU 命令引用。
 * 立即析构就是 UAF。本类型只负责「CPU 侧身份失效」，物理回收由延迟退役队列按
 * 完成证据决定。
 *
 * 线程契约：**拥有者线程**。渲染侧所有句柄分配/释放都在主线程录制阶段；跨线程
 * 读由遥测快照在帧边界取副本完成。存储层不加锁。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`、`<hgl/type/ManagedArray.h>`、
 * `<hgl/type/Smart.h>`；本头文件不主动打印日志。
 */

#include <hgl/core/ResourceControlStore.h>
#include <hgl/core/ResourceAuthority.h>
#include <hgl/core/ResourceReleaseContext.h>
#include <hgl/sync/Atomic.h>
#include <hgl/type/Smart.h>

namespace hgl
{
    class ResourceDependencyGraph;

    /**
     * 关闭准入所需的依赖侧普查（rh2-domain-close-leases）。
     *
     * 槽表不希望为了「还有谁在依赖本域的资源」而完整引入依赖图头文件，因此这里只
     * 声明查询函数；定义见 `ResourceDependencyGraph.h`（inline）。向 `TryClose` 传入
     * 图指针的调用方必须包含该头文件，否则会得到链接期未解析符号，而不是难懂的
     * 「访问不完整类型」编译错误。
     */
    namespace dependency_census
    {
        /// 仍指向 `domain` 内资源、且尚未归还的租约条数。
        uint32 LiveLeasesOnDomain(const ResourceDependencyGraph *graph, uint64 domain) noexcept;

        /// 仍指向 `domain` 内资源的依赖边条数（含手动登记，含带租约的边）。
        uint32 IncomingEdgesOnDomain(const ResourceDependencyGraph *graph, uint64 domain) noexcept;

        /// 已持有图边界时的同名查询：不再加锁（图的锁非递归）。
        uint32 LiveLeasesOnDomainUnderBoundary(const ResourceDependencyGraph *graph, uint64 domain) noexcept;
        uint32 IncomingEdgesOnDomainUnderBoundary(const ResourceDependencyGraph *graph, uint64 domain) noexcept;

        /// 进入/离开图的串行化边界（空图 = 无操作）。必须配对，优先用下面的 `Boundary`。
        void EnterBoundary(const ResourceDependencyGraph *graph) noexcept;
        void LeaveBoundary(const ResourceDependencyGraph *graph) noexcept;

        /**
         * 跨多步持有图串行化边界的 RAII 守卫（rh2-dependency-admission）。
         *
         * 域关闭准入靠它把「禁止新生产 → 身份失效 → 普查占用 → 标记关闭」并成
         * 一个不可插入的步骤；持有期间只能用 `*UnderBoundary` 查询。
         */
        class Boundary
        {
            const ResourceDependencyGraph *graph;

        public:

            explicit Boundary(const ResourceDependencyGraph *g) noexcept : graph(g)
            {
                EnterBoundary(graph);
            }

            ~Boundary() noexcept { LeaveBoundary(graph); }

            Boundary(const Boundary &) = delete;
            Boundary &operator=(const Boundary &) = delete;
        };
    }

    /**
     * 违约关闭的**进程级**累计（跨所有槽表类型）。
     *
     * `GenerationalSlotMap::BreachCloseCount()` 是每个模板实例各一份（按表类型），
     * 指标/协议侧需要的是「本进程一共发生过几次带占用的关闭」。两者同点自增，
     * 前者用于按类型的诊断，后者用于健康判据（B0.4 冻结：breach_close != 0 即不健康）。
     *
     * 进程级计数会被任意线程的槽表析构自增、被调试线程读取，必须是原子量：
     * 普通 uint32 的并发读改写是数据竞争（UB），不是「偶尔读到旧值」。
     */
    inline hgl::atom_uint32 &ResourceBreachCloseTotalRef() noexcept
    {
        static hgl::atom_uint32 total{0};
        return total;
    }

    inline uint32 GetResourceBreachCloseTotal() noexcept { return ResourceBreachCloseTotalRef().load(); }

    template<typename Tag, typename Payload>
    class GenerationalSlotMap
    {    public:

        using Handle = ResourceHandle<Tag>;
        using Store  = ResourceControlStore<Tag, Payload>;
        using Stats  = typename Store::Stats;
        using ReleaseResult = SlotReleaseResult;

        /// 显式关闭的结论：占用未清时必须可判定地阻塞，而不是强行销毁。
        enum class CloseResult : uint8
        {
            Closed = 0,
            BlockedByUses,   ///< 仍有借用/在途任务：域已进入 Closing，可清干净后重试
            AlreadyClosed,
            Failed,
            BlockedByLeases, ///< 仍有指向本域资源的在世依赖租约（rh2-domain-close-leases）
        };

        /**
         * 关闭被阻塞时的可归因占用（rh2-domain-close-leases）。
         *
         * 「为什么关不掉」必须是具体的数，而不是一个笼统的 Blocked 结论：调用方据此
         * 决定去归还租约、等回收任务完成，还是撤销借用。每次关闭尝试都会写回全部字段
         * （`Failed` 写全 0；`AlreadyClosed` 保持原值不覆盖）。
         *
         * `Any()` 只问「是否还有占用挡住关闭」，故不计 `dependency_edges`：手动登记的
         * 边属于依赖方的生命周期，不阻塞关闭，但必须被如实报告并留待按域清理。
         */
        struct CloseBlockers
        {
            uint32 borrow_slots          = 0;   ///< 仍有借用未归还的槽位数
            uint32 pending_release_tasks = 0;   ///< 绑定释放上下文的在途任务数
            uint32 unsettled_releases    = 0;   ///< 借用已归零但载荷没能入推迟表（责任仍挂在槽位）
            uint32 dependency_leases     = 0;   ///< 指向本域资源的在世依赖租约数
            uint32 dependency_edges      = 0;   ///< 指向本域资源的未解除依赖边数（含手动）

            bool Any() const noexcept
            {
                return borrow_slots != 0 || pending_release_tasks != 0 ||
                       unsettled_releases != 0 || dependency_leases != 0;
            }
        };
        using Authority = SlotMapAuthority<Tag, Payload>;

    private:

        /// 独立控制存储：本表与全部借用租约共享所有权。
        SharedPtr<Store> store { new Store() };

        /// 独立活目录中的解析后端（owner 析构即注销）。
        SharedPtr<ResourceAuthority> authority;
        bool authority_registered = false;

        /// 见 `AuthorityMode`：true = 只发身份，不登记活目录。
        bool identity_only_authority = false;

        /**
         * 可选的释放上下文：关闭时必须把「仍在途的回收任务」也算作占用。
         *
         * 只保留状态块的**弱引用**与稳定 ID：上下文对象先死时这里不会变成
         * 悬空裸指针，读取在途数时提升为强引用，读完即释放。
         */
        WeakPtr<ReleaseContextStore> release_store;
        uint64                       release_context_id = 0;

        /**
         * 关闭是否经 `TryClose` 准入通过（rh2-domain-close-leases）。
         *
         * 违约关闭与准入关闭必须在事后可区分：上层协议据此判断「owner 是在占用清空后
         * 正常析构」还是「owner 带着借用/租约就死了」。析构兜底不会置位。
         */
        bool close_admitted = false;

    public:

        /**
         * 绑定释放上下文（rh2-domain-close-leases / rh2-release-context）。
         *
         * 绑定后 `TryClose` 会把「在途回收任务」算作占用并与借用分别归因：仍有借用或
         * 在途任务时返回 `BlockedByUses`，指向本域的在世依赖租约返回 `BlockedByLeases`，
         * 两者都不会强行销毁域。传 nullptr 解除绑定。
         */
        void BindReleaseContext(ResourceReleaseContext *context) noexcept
        {
            if (!context)
            {
                release_store = WeakPtr<ReleaseContextStore>();
                release_context_id = 0;
                return;
            }

            release_store = WeakPtr<ReleaseContextStore>(context->GetStore());
            release_context_id = context->GetId();
        }

        /// 已绑定的释放上下文 ID（0 = 未绑定）。身份不是裸地址，同址重建不会串号。
        uint64 BoundReleaseContextId() const noexcept { return release_context_id; }

        uint32 PendingReleaseTaskCount() const noexcept
        {
            SharedPtr<ReleaseContextStore> store = release_store.lock();

            // 上下文已消亡/已关闭 ⇒ 不存在可等待的在途任务（未完成部分已按 Lost 记）。
            if (!store || !store->IsAlive())
                return 0;

            return store->GetStats().pending;
        }

    public:

        /**
         * 构造即打开「槽表在世」凭据（rh-p1c-table-lifetime）。
         *
         * 控制存储被拆成独立 `SharedPtr` 对象后，「存储活着」与「本表活着」是两件事：
         * 借用租约各持一份强引用，本表析构后存储仍可合法存活到最后一次归还。任何按
         * 「存储是否可达」做的寿命判断都会把已析构的 facade 当成可用对象，故本表在
         * 自己的构造/析构里维护这个标志，凭据只在构造与析构之间为真。
         */
        GenerationalSlotMap() noexcept
        {
            store->OpenTableLifetime();
        }

        ~GenerationalSlotMap()
        {
            // 第一句必须关闭槽表寿命凭据：此后任何按存储取得的读取租约都会被判无效，
            // 不会再有线程进入本对象的成员。先于日志/域关闭/计数，也不与任何锁交错。
            store->EndTableLifetime();

            // 带着占用析构 = 违约关闭：必须可归因（本头文件不打日志，只留计数）。
            // 兜底路径只做「槽位逻辑失效 + 关闭域」，绝不触碰设备或分配器，也不替在途
            // 回收任务编造完成结论——任务终态仍由释放上下文按超时/Lost 判定。
            if (store->HasOutstandingBorrows() || PendingReleaseTaskCount() != 0)
            {
                ++BreachCloseCountRef();
                ResourceBreachCloseTotalRef().fetch_add(1u);
            }

            UnregisterAuthority();

            // 所有者析构 = 违约关闭的兜底：域必须关闭，否则旧句柄会一直指向
            // 一个再也不会有人解析的域。显式关闭过的owner重复调用返回 false。
            if (store->GetDomain() != 0)
                CloseDomain();
        }

        /// 违约关闭次数（按表类型统计的进程级计数，供诊断与测试归因）。
        static uint32 &BreachCloseCountRef() noexcept
        {
            static uint32 count = 0;
            return count;
        }

        static uint32 BreachCloseCount() noexcept { return BreachCloseCountRef(); }

        /// 表持有域绑定与控制块，复制会产生两套「同一身份」的解析后端。
        GenerationalSlotMap(const GenerationalSlotMap &) = delete;
        GenerationalSlotMap &operator=(const GenerationalSlotMap &) = delete;

    private:

        bool RegisterAuthority() noexcept
        {
            // IdentityOnly：本表不向可跨线程的活目录暴露槽位读入口，没有可登记项。
            if (identity_only_authority)
                return true;

            if (authority_registered)
                return true;

            const uint64 domain = store->GetDomain();
            if (domain == 0)
                return false;

            if (!authority)
                authority = SharedPtr<ResourceAuthority>(
                    static_cast<ResourceAuthority *>(new Authority(store)));

            if (!GetResourceAuthorityDirectory().Register(authority))
                return false;

            authority_registered = true;
            return true;
        }

        /**
         * 从活目录注销本域。
         *
         * 只在本域确实已不在目录里时清除登记标志：目录侧已改用阻塞互斥，
         * `Unregister` 只有「移除成功」与「本来就不在」两种结果；这里仍用一次
         * `Find` 做二次确认，将来若目录引入新的失败态，宁可保留标志（下次
         * 注销会再试），也不静默泄漏条目 —— 泄漏会让目录槽被永久占用，最终
         * 使后续域无法登记。
         */
        void UnregisterAuthority() noexcept
        {
            if (!authority_registered)
                return;

            ResourceAuthorityDirectory &directory = GetResourceAuthorityDirectory();
            const uint64 domain = store->GetDomain();

            const bool removed = directory.Unregister(domain);

            authority_registered = removed || !directory.Find(domain).valid();
        }

    public:

        /// 控制存储裸指针（借用租约构造用；持有 `ShareControlStore()` 才保证寿命）。
        Store *GetControlStore() const noexcept { return store; }

        /// 共享控制存储强引用（`ResourceBorrow` 用它跨越 owner 生命周期）。
        /// 共享控制存储所有权。**强引用只延长存储寿命，不延长槽表寿命**；
        /// 需要「表还在世」的判据请看 `ResourceControlStore::IsTableAlive()`。
        SharedPtr<Store> ShareControlStore() const noexcept { return store; }

        /**
         * 域的可解析性。
         *
         * `Resolvable`（默认）：绑定域时把控制存储登记进进程级活目录，句柄可经
         * `ResolveLiveResource` 解析到载荷 —— 解析读的是槽位，因此仍受拥有者线程
         * 契约约束。
         *
         * `IdentityOnly`：本表**只**发放身份，不登记活目录。适用于「全局身份铸造、
         * 载荷由别处拥有」的注册表（例如 buffer/纹理本体身份）：这类表不需要被任何
         * 线程按句柄反查，因此不把它暴露给可跨线程调用的活目录，避免槽位读与登记写
         * 在不同线程上交错。代价是 `ResolveLiveResource` 对这种句柄一律返回空，
         * 与「结构有效 ≠ 存活」的契约一致。
         */
        enum class AuthorityMode : uint8
        {
            Resolvable = 0,
            IdentityOnly,
        };

        bool BindDomain(const uint64 domain_id, const AuthorityMode mode = AuthorityMode::Resolvable) noexcept
        {
            const bool requested_identity_only = (mode == AuthorityMode::IdentityOnly);

            // 幂等重复绑定：同一个域再次调用只补登记。
            if (store->GetDomain() == domain_id && domain_id != 0)
            {
                if (requested_identity_only != identity_only_authority)
                {
                    if (requested_identity_only)
                        UnregisterAuthority();

                    identity_only_authority = requested_identity_only;
                }

                return RegisterAuthority();
            }

            if (!store->BindDomain(domain_id))
                return false;

            if (requested_identity_only != identity_only_authority)
            {
                if (requested_identity_only)
                    UnregisterAuthority();

                identity_only_authority = requested_identity_only;
            }

            return RegisterAuthority();
        }

        AuthorityMode GetAuthorityMode() const noexcept
        {
            return identity_only_authority ? AuthorityMode::IdentityOnly : AuthorityMode::Resolvable;
        }

        /// 安装借用归还钩子（转发到本表的控制存储）。
        void SetBorrowReturnHook(typename Store::BorrowReturnHook hook, void *user) noexcept
        {
            store->SetBorrowReturnHook(hook, user);
        }

        uint64 GetDomain() const noexcept { return store->GetDomain(); }

        /**
         * 重建底层控制存储（关闭后重新开始生产用）。
         *
         * 前置由本方法**自行校验**，不再只靠调用方自觉：旧存储必须已经没有任何
         * 在世身份、借用、预留槽、待取走的推迟载荷或在途释放任务。否则换掉存储
         * 会把这些责任（尤其是 `pending_released` 里的载荷）直接丢掉。
         * 在途借用仍持旧存储的强引用，归还时只会操作旧存储，不会串到新域；但
         * 「借用未归还」本身就不允许重建。
         *
         * 旧表寿命凭据在此关闭，新存储以「表在世」状态打开，随后由 `BindDomain`
         * 绑定新域。
         *
         * @return false = 前置不满足或新存储分配失败（旧存储保持可用）
         */
        bool ResetStore() noexcept
        {
            if (store)
            {
                const typename Store::Stats old_stats = store->GetStats();

                // 旧域必须已经被判定关闭：身份域还开着就换存储，等于让仍在册的
                // 身份失去唯一权威，之后既查不到也无法宣告失效。
                const uint64 old_domain = store->GetDomain();

                if (old_domain != 0)
                {
                    // 必须查这个 Store 自己的权威后端：使用自定义 authority 的
                    // Store 在全局表里根本查不到自己的域，旧实现会永远拒绝重建。
                    const ResourceDomainRegistry *authority = store->GetDomainAuthority();
                    ResourceDomainInfo old_info;

                    if (!authority ||
                        !authority->Query(old_domain, old_info) ||
                        old_info.state != ResourceDomainState::Closed)
                        return false;
                }

                if (old_stats.live_count != 0 ||
                    old_stats.borrowed_count != 0 ||
                    old_stats.reserved_count != 0 ||
                    store->PendingReleaseCount() != 0 ||
                    store->UnsettledReleaseCount() != 0 ||   // 入表失败、零借用但仍挂着的载荷
                    PendingReleaseTaskCount() != 0)
                    return false;
            }

            SharedPtr<Store> fresh;

            // 必须**继承旧存储的权威后端**：使用自定义 authority 的 Store 一旦换成
            // 默认全局表，新域会被登记进全局表、后续存活判定也查全局表 ⇒ 新域上
            // 的身份全部判死（登记/借用全部失败）。仅在旧存储确实用了自定义权威时
            // 才改写，默认路径保持零成本。
            const ResourceDomainRegistry *previous_authority =
                store ? store->GetDomainAuthority() : nullptr;

            try
            {
                fresh = SharedPtr<Store>(new Store());
            }
            catch (...)
            {
                return false;
            }

            if (!fresh)
                return false;

            if (previous_authority && previous_authority != &GetResourceDomainRegistry())
            {
                if (!fresh->SetDomainAuthority(previous_authority))
                    return false;   // 旧存储保持可用：不换、不改任何状态
            }

            UnregisterAuthority();

            if (store)
                store->EndTableLifetime();

            store                  = fresh;
            store->OpenTableLifetime();

            authority            = SharedPtr<ResourceAuthority>();
            authority_registered = false;
            close_admitted       = false;
            release_store        = WeakPtr<ReleaseContextStore>();
            release_context_id   = 0;

            return true;
        }

        bool SetDomainAuthority(const ResourceDomainRegistry *authority) noexcept
        {
            return store->SetDomainAuthority(authority);
        }

        const ResourceDomainRegistry *GetDomainAuthority() const noexcept
        {
            return store->GetDomainAuthority();
        }

        bool SetSlotCapacityForTesting(const uint32 limit) noexcept
        {
            return store->SetSlotCapacityForTesting(limit);
        }

        uint32 SlotCapacityLimit() const noexcept { return store->SlotCapacityLimit(); }

        /**
         * 关闭本表的域（所有者显式关闭、且**不需要**准入时调用）。
         *
         * 语义：先让全部槽位失效，再把域置为 Closing→Closed。此后任何解析都必然
         * 失败。**注意**：本函数不做任何占用准入（借用、在途回收任务、依赖租约），
         * 只用于「调用方已自行保证安全」的收尾与析构兜底；需要准入请用 `TryClose`。
         * 本路径不会置位 `ClosedViaAdmission()`。
         *
         * @return false = 未绑定域 / 权威缺失 / 该域已经 Closed（重复关闭）
         */
        bool CloseDomain() noexcept
        {
            const uint64 domain = store->GetDomain();
            ResourceDomainRegistry *domain_registry =
                const_cast<ResourceDomainRegistry *>(store->GetDomainAuthority());

            if (domain == 0 || !domain_registry)
                return false;

            store->InvalidateAll();

            if (!domain_registry->BeginClose(domain))
            {
                // 已经是 Closed：本次没有新的关闭动作，但目录条目同样不再需要。
                // 不在这里注销，重复关闭会让条目一直占用目录槽直到本表析构。
                UnregisterAuthority();
                return false;
            }

            const bool closed = domain_registry->MarkClosed(domain);

            // 域已关闭：目录条目不再需要；旧句柄经目录查找直接失败。
            UnregisterAuthority();

            return closed;
        }

        /// 是否仍有借用未归还（上层关闭协议据此返回 Blocked）。
        bool HasOutstandingBorrows() const noexcept { return store->HasOutstandingBorrows(); }

        /**
         * 显式关闭（rh2-domain-close-leases）。
         *
         * 顺序即语义：
         *   1. `BeginClose` —— 先禁止新生产（新登记、新解析、新借用一律拒绝）；
         *   2. `InvalidateAll` —— 既有句柄立即失效，借用者仍持有载荷，物理回收推迟；
         *   3. 采集**可归因**的占用；
         *   4. 仍有指向本域的在世依赖租约 → `BlockedByLeases`；仍有借用或在途回收任务
         *      → `BlockedByUses`；两者都没有才进入下一步；
         *   5. `MarkClosed` + 注销权威，并记录「本次关闭经准入通过」。
         *
         * 被阻塞时域停留在 Closing：占用清完后重试即可成功；已 Closed 后重复调用返回
         * `AlreadyClosed`。手动登记的依赖边**不**阻塞关闭（它的存亡属于依赖方的生命
         * 周期，且摘边本就是调用方的既定责任），但会计入 `dependency_edges`，关闭成功
         * 后由调用方用 `RemoveAllAsDependencyOnDomain` 清掉指向死域的残留边。
         *
         * @param graph        依赖图；nullptr = 无法普查租约，只按表内占用判定
         * @param out_blockers 非空时写入本次采集的占用归因（阻塞与成功路径都会写）
         *
         * ⚠ 本函数**不交出载荷**：无借用槽位的载荷指针在 `InvalidateAll` 中被清空，
         * 之后的 `TakeAllAlive` 恒为空。所有者销毁路径必须用
         * `TryCloseAndTakeAlive`，否则会同时出现「关闭成功」与「载荷全部泄漏」。
         */
        CloseResult TryClose(const ResourceDependencyGraph *graph = nullptr,
                             CloseBlockers *out_blockers = nullptr) noexcept
        {
            const uint64 domain = store->GetDomain();
            ResourceDomainRegistry *domain_registry =
                const_cast<ResourceDomainRegistry *>(store->GetDomainAuthority());

            if (domain == 0 || !domain_registry)
            {
                if (out_blockers)
                    *out_blockers = CloseBlockers();

                return CloseResult::Failed;
            }

            // 普查与失效必须在同一边界内完成，否则「普查时没人依赖、标记关闭前
            // 刚好有人登记」会让一个带着在世租约的域被判成可关闭。
            const dependency_census::Boundary boundary(graph);

            // 已在 Closed：重复关闭可判定。
            if (!domain_registry->BeginClose(domain))
                return CloseResult::AlreadyClosed;

            // 关闭尝试立即禁止新生产；已有句柄同时失效。
            store->InvalidateAll();

            CloseBlockers blockers;
            blockers.borrow_slots          = BorrowedSlotCount();
            blockers.pending_release_tasks = PendingReleaseTaskCount();
            blockers.unsettled_releases    = UnsettledReleaseCount();
            blockers.dependency_leases     = dependency_census::LiveLeasesOnDomainUnderBoundary(graph, domain);
            blockers.dependency_edges      = dependency_census::IncomingEdgesOnDomainUnderBoundary(graph, domain);

            if (out_blockers)
                *out_blockers = blockers;

            if (blockers.dependency_leases != 0)
                return CloseResult::BlockedByLeases;

            if (blockers.borrow_slots != 0 || blockers.pending_release_tasks != 0 ||
                blockers.unsettled_releases != 0)
                return CloseResult::BlockedByUses;

            if (!domain_registry->MarkClosed(domain))
                return CloseResult::AlreadyClosed;

            UnregisterAuthority();
            close_admitted = true;

            return CloseResult::Closed;
        }

        /**
         * 准入关闭 + 载荷移交（rh-close-handout）：**所有者销毁路径的唯一入口**。
         *
         * 与 `TryClose` 的步骤顺序完全一致，唯一区别在第 2 步：无借用槽位的载荷
         * 不是被丢弃，而是追加进 `out_alive` 交回所有者。
         *
         * 为什么不能用 `TryClose` + `TakeAllAlive` 组合：
         * `TryClose` 内部的 `InvalidateAll` 已经把无借用槽位的 `payload` 清空，
         * 之后的 `TakeAllAlive` 必然返回空表 —— 「关闭成功」与「载荷一个都没回收」
         * 同时成立，闭合关系（标识销毁 ⇔ 载荷回收）被静默破坏。
         *
         * 结论语义与移交的关系：
         * - `Closed` / `BlockedByUses` / `BlockedByLeases`：**三种结论下 `out_alive`
         *   都可能非空**，调用方无论结论如何都必须处置它（销毁或转交下游）；
         *   被阻塞时域停留在 Closing，载荷身份已失效，不会再被解析。
         * - `AlreadyClosed` / `Failed`：没有任何槽位被失效，`out_alive` 保持不变。
         *
         * 借用中的载荷永不在此移交：借用归还时才进入 `pending_released`，
         * 由 `TakePendingReleased` 收割，因此本函数不会提前销毁借用中的对象。
         *
         * @param out_alive    接收本次移交的载荷（追加，不覆盖）
         * @param graph        依赖图；nullptr = 只按表内占用判定
         * @param out_blockers 非空时写入本次采集的占用归因
         */
        CloseResult TryCloseAndTakeAlive(ValueArray<Payload *> &out_alive,
                                         const ResourceDependencyGraph *graph = nullptr,
                                         CloseBlockers *out_blockers = nullptr) noexcept
        {
            const uint64 domain = store->GetDomain();
            ResourceDomainRegistry *domain_registry =
                const_cast<ResourceDomainRegistry *>(store->GetDomainAuthority());

            if (domain == 0 || !domain_registry)
            {
                if (out_blockers)
                    *out_blockers = CloseBlockers();

                return CloseResult::Failed;
            }

            const dependency_census::Boundary boundary(graph);

            if (!domain_registry->BeginClose(domain))
                return CloseResult::AlreadyClosed;

            // 禁止新生产、既有句柄失效，并把无借用载荷交给调用方。
            store->InvalidateAllAndTakeAlive(out_alive);

            CloseBlockers blockers;
            blockers.borrow_slots          = BorrowedSlotCount();
            blockers.pending_release_tasks = PendingReleaseTaskCount();
            blockers.unsettled_releases    = UnsettledReleaseCount();
            blockers.dependency_leases     = dependency_census::LiveLeasesOnDomainUnderBoundary(graph, domain);
            blockers.dependency_edges      = dependency_census::IncomingEdgesOnDomainUnderBoundary(graph, domain);

            if (out_blockers)
                *out_blockers = blockers;

            if (blockers.dependency_leases != 0)
                return CloseResult::BlockedByLeases;

            if (blockers.borrow_slots != 0 || blockers.pending_release_tasks != 0 ||
                blockers.unsettled_releases != 0)
                return CloseResult::BlockedByUses;

            if (!domain_registry->MarkClosed(domain))
                return CloseResult::AlreadyClosed;

            UnregisterAuthority();
            close_admitted = true;

            return CloseResult::Closed;
        }

        /**
         * 只读采集当前占用，**不**让域进入 Closing。
         *
         * 供「动手前先看谁在挡」的调用方（关闭协议、诊断面板）使用。
         */
        CloseBlockers PeekCloseBlockers(const ResourceDependencyGraph *graph = nullptr) const noexcept
        {
            const uint64 domain = store->GetDomain();

            const dependency_census::Boundary boundary(graph);

            CloseBlockers blockers;
            blockers.borrow_slots          = BorrowedSlotCount();
            blockers.pending_release_tasks = PendingReleaseTaskCount();
            blockers.unsettled_releases    = UnsettledReleaseCount();
            blockers.dependency_leases     = dependency_census::LiveLeasesOnDomainUnderBoundary(graph, domain);
            blockers.dependency_edges      = dependency_census::IncomingEdgesOnDomainUnderBoundary(graph, domain);

            return blockers;
        }

        /// 域是否经 `TryClose` 准入关闭（析构兜底不置位，用于区分正常/违约收尾）。
        bool ClosedViaAdmission() const noexcept { return close_admitted; }

        /// 把设备代际同时写入本表与域记录（完整 64 位，不截断）。
        ///
        /// 只允许在任何资源登记之前绑定一次；设备重建必须建立新域，
        /// 不允许对已发过身份的存活域原地改代际。
        bool BindDeviceGeneration(const uint64 generation) noexcept
        {
            const uint64 domain = store->GetDomain();
            ResourceDomainRegistry *domain_registry =
                const_cast<ResourceDomainRegistry *>(store->GetDomainAuthority());

            if (domain == 0 || !domain_registry)
                return false;

            const uint64 previous = store->ExpectedDeviceGeneration();

            // 先改本表期望（失败时域记录未动，无部分更新）。
            if (!store->BindExpectedDeviceGeneration(generation))
                return false;

            if (!domain_registry->SetDeviceGeneration(domain, generation))
            {
                store->BindExpectedDeviceGeneration(previous);   // 回滚，保持无部分更新
                return false;
            }

            return true;
        }

        uint64 GetDeviceGeneration() const noexcept
        {
            return store->ExpectedDeviceGeneration();
        }

        /// 设备代际推进（设备重建模拟）：让全部旧句柄失效，且**不再接受**新分配。
        ///
        /// 真实设备重建必须建立新域；本接口只用于证明「旧表不会被复用」。
        void AdvanceDeviceGeneration() noexcept
        {
            store->AdvanceExpectedDeviceGeneration();
            store->InvalidateAll();
        }

        Handle Acquire(Payload *payload) { return store->Acquire(payload); }

        /**
         * 诊断/断言用的非租约观察（rh2-borrow）。
         *
         * 这里**不再**提供名为 `Resolve` 的公开裸指针入口：调用方必须显式选择
         * 「我要一份有租约的借用」(`ResourceBorrow`) 还是「我只是在诊断里看一眼」。
         * 本函数的返回值**不得**跨帧/跨调用持有 —— 它不阻止物理回收；每次调用都
         * 计入 `GetUnleasedPeekCount()`，便于逐表归因未走租约的生产解析。
         */
        Payload *PeekForDiagnostics(const Handle handle) { return store->PeekUnleased(handle); }
        const Payload *PeekForDiagnostics(const Handle handle) const { return store->PeekUnleased(handle); }

        /// 本表无租约裸指针窥探的累计次数（生产逃逸归因用，rh2-borrow）。
        uint64 GetUnleasedPeekCount() const noexcept { return store->GetStats().unleased_peek_count; }

        bool IsAlive(const Handle handle) const noexcept { return store->IsAlive(handle); }

        /// 带原因的借用结论；成功时返回的载荷必须由 `ReturnBorrow` 归还。
        BorrowStatus TryBorrow(const Handle handle, Payload *&out_payload) noexcept
        {
            return store->TryBorrow(handle, out_payload);
        }

        /// 登记事务的槽表侧容量预留（兼容入口）：只预留容量，不改变身份。
        bool ReserveSlotCapacityForRegistration() noexcept
        {
            return store->ReserveSlotCapacityForRegistration();
        }

        using RegistrationReservation = typename Store::RegistrationReservation;

        /// 两阶段登记的真实预留（rh2-registry-commit）：索引/控制块/授权准入全部前移。
        RegistrationReservation ReserveRegistration(Payload *payload)
        {
            return store->ReserveRegistration(payload);
        }

        /// 提交预留：不分配。域关闭/设备换代 ⇒ 就地取消并返回无效句柄。
        Handle CommitRegistration(const RegistrationReservation &reservation) noexcept
        {
            return store->CommitRegistration(reservation);
        }

        /// 取消预留：不分配，载荷所有权交回调用方。
        void CancelRegistration(const RegistrationReservation &reservation) noexcept
        {
            store->CancelRegistration(reservation);
        }

        /// 预留凭据对应的（尚未提交的）身份：仅供登记事务做依赖边预检，不可解析。
        Handle ReservationIdentity(const RegistrationReservation &reservation) const noexcept
        {
            if (!reservation.valid)
                return Handle();

            return Handle::Make(store->GetDomain(),
                                typename Handle::SlotRef{reservation.index, reservation.generation});
        }

        bool ReturnBorrow(const Handle handle) noexcept { return store->ReturnBorrow(handle); }

        void TakePendingReleased(ValueArray<Payload *> &out) { store->TakePendingReleased(out); }

        /// 重试未能入表的最后一次借用归还（所有者线程调用）。
        uint32 RetryPendingReleases() noexcept { return store->RetryPendingReleases(); }

        /// 所有者入口主动收敛：重试入表并反复运行归还钩子，不依赖后续帧。
        uint32 DrainSettleableWork() noexcept { return store->DrainSettleableWork(); }

        /// 热路径是否留下了待收敛工作（只读）。
        bool NeedsDrain() const noexcept { return store->NeedsDrain(); }

        /// 借用归还钩子在一次调用内最多重跑的轮数（诊断/门禁用）。
        static constexpr uint32 kBorrowHookRounds = Store::kBorrowHookRounds;

        /// 是否仍有可结算但未交给所有者的工作（只读）。
        bool HasSettleableWork() const noexcept { return store->HasSettleableWork(); }

        /// 身份已失效但载荷仍挂在槽位上的数量（含入表失败的重试项）。
        uint32 UnsettledReleaseCount() const noexcept { return store->UnsettledReleaseCount(); }

        /// 诊断遍历「身份已失效、载荷仍在槽位」的条目（只读，不按借用数过滤）。
        template<typename Visitor>
        void VisitPendingReleaseSlots(Visitor &&fn) const noexcept
        {
            store->VisitPendingReleaseSlots(fn);
        }

        using PendingRelease = typename Store::PendingRelease;

        void TakePendingReleaseRecords(ValueArray<PendingRelease> &out)
        {
            store->TakePendingReleaseRecords(out);
        }

        const ValueArray<PendingRelease> &PeekPendingReleases() const noexcept
        {
            return store->PeekPendingReleases();
        }

        uint32 BorrowedSlotCount() const noexcept { return store->BorrowedSlotCount(); }

        /// 诊断遍历当前仍有未归还借用的槽位（只读）。
        template<typename Visitor>
        void VisitBorrowedSlots(Visitor &&fn) const noexcept
        {
            store->VisitBorrowedSlots(fn);
        }

        /// 只读列举可解析的在世身份；回调不得修改本表。
        template<typename Visitor>
        void VisitAliveHandles(Visitor &&fn) const noexcept
        {
            store->VisitAliveHandles(fn);
        }

        /// 指定身份的未归还借用数（0 = 未被借用/身份无效）。不改变任何状态。
        uint32 BorrowCountOf(const Handle handle) const noexcept { return store->BorrowCountOf(handle); }

        /// 推迟表中尚未被收割的载荷数（只读；不得用 TakePendingReleased 采集）。
        uint32 PendingReleaseCount() const noexcept { return store->PendingReleaseCount(); }

        /// 三态释放：可区分「已交出」「因借用推迟」「失败且未变」。
        ReleaseResult ReleaseSlot(const Handle handle, Payload *&out_payload) noexcept
        {
            return store->ReleaseSlot(handle, out_payload);
        }

        /**
         * 物理销毁前的「必须失效」释放（不分配内存）。
         *
         * 与 `ReleaseSlot` 的差异见 `ResourceControlStore::ReleaseSlotGuaranteed`：
         * 空闲表收不下时封存槽位而不是让身份重新变活。仅当调用方已经确认载荷可以
         * 销毁时使用；`DeferredUses` 表示仍有借用，**不得**销毁载荷。
         */
        ReleaseResult ReleaseSlotGuaranteed(const Handle handle, Payload *&out_payload) noexcept
        {
            return store->ReleaseSlotGuaranteed(handle, out_payload);
        }

        /// 兼容包装：只在真正交出载荷时返回它。
        Payload *Release(const Handle handle) noexcept { return store->Release(handle); }

        Stats GetStats() const noexcept { return store->GetStats(); }

        Handle FindHandle(const Payload *payload) const noexcept
        {
            return store->FindHandle(payload);
        }

        template<typename Predicate>
        Handle FindIf(Predicate &&pred) const noexcept
        {
            return store->FindIf(pred);
        }

        void InvalidateAll() noexcept { store->InvalidateAll(); }

        uint32 Capacity() const noexcept { return store->Capacity(); }

        void TakeAllAlive(ValueArray<Payload *> &out) const { store->TakeAllAlive(out); }

        bool SetFreeSlotGenerationForTesting(const uint32 index,
                                             const uint32 generation) noexcept
        {
            return store->SetFreeSlotGenerationForTesting(index, generation);
        }

        /// 测试专用故障注入（委托控制存储）。
        void SetFaultInjectionForTesting(const bool acquire_failure,
                                         const bool free_reserve_failure,
                                         const bool pending_reserve_failure,
                                         const bool pending_commit_failure = false) noexcept
        {
            store->SetFaultInjectionForTesting(acquire_failure,
                                               free_reserve_failure,
                                               pending_reserve_failure,
                                               pending_commit_failure);
        }
    };
}//namespace hgl
