#pragma once

#include<hgl/log/LogModules.h>
#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/assets/PrimitiveAssetSpec.h>
#include <hgl/core/AssetAdmissionGate.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/type/ValueArray.h>

namespace hgl
{
    namespace scene
    {
        class GeometryAssetRegistry;
    }

    namespace mtl
    {
        class MaterialRecipeRegistry;
    }
}

namespace hgl::scene
{
    /**
     * 图元资产注册器 —— 「几何 + 材质配方」绑定结果的**唯一真值**。
     *
     * 它刻意不做解析，只做**装配**：几何来自 `GeometryAssetRegistry`（按路径/规约，
     * 该给的 GPU 资源由几何句柄自己负责异步就绪），配方来自 `MaterialRecipeRegistry`
     * （按名）。于是同一份几何或配方可以被任意多个图元资产共享，各自只是一份
     * 「指向谁的指针数组」。
     *
     * 所有权与生命周期：
     * - 本表拥有 `PrimitiveAsset` 及其变体数组；
     * - 表里的几何/配方指针都是**裸观察指针**，指向两个注册器 —— 因此本表必须在
     *   那两个注册器清空之前清空（`GraphicsContext::Shutdown` 里顺序已保证）。
     *
     * 依赖约定（rh4-pc-3）：绑定 `ResourceDependencyGraph` 后，每条条目在**身份提交的
     * 同一次事务里**登记一条 `图元 → 几何` 的权威持久边（reason = `primitive.geometry`）。
     * 于是几何侧的卸载准入能普查到「还有图元指着我」并拒绝卸载，而不是靠关闭顺序的
     * 君子协定。条目销毁（`Clear()`）时按 dependent 身份摘掉自己的出边 —— 不摘的话
     * 几何将永远卸载不掉。未绑定图（nullptr）时行为与接入前完全一致。
     *
     * 线程约定：只在主线程使用（首次装配可能触发几何创建）。
     */
    class PrimitiveAssetRegistry : public ::hgl::AssetAdmissionGate
    {
    private:
        struct Entry
        {
            scene::PrimitiveAsset                  asset;      ///<对外可见的绑定
            hgl::ValueArray<scene::PrimitiveVariant> variants; ///<装配期变体来源；asset 构造时复制进自持存储(rh4-pc-4f)，不再裸借本数组
            hgl::ManagedArray<::hgl::mtl::MaterialRecipe> owned_recipes; ///<运行时登记的内联配方副本；asset 变体指向此存储，随条目同寿
            OSString                        source_path;///<来源 `.primitive.toml`(可为空)
            U8String                        resource_id;

            /// 本条目的权威身份（提交成功后回填）；摘出边时按它定位 dependent。
            PrimitiveHandle                 handle;

            /// 装配时解析到的几何身份；登记依赖边的 dependency 端。
            GeometryHandle                  geometry_handle;
        };

        scene::GeometryAssetRegistry *                 geometry_registry = nullptr;
        hgl::mtl::MaterialRecipeRegistry *recipe_registry = nullptr;

        /// 跨域依赖图（rh4-pc-3）。不拥有；nullptr = 不登记依赖边（接入前行为）。
        ResourceDependencyGraph *               dependency_graph = nullptr;

        /// 图寿命证明：没有它就解引用图等于赌博（登记边会被别的线程关闭/析构打断）。
        ResourceUnloadAdmission                  graph_admission;

        /// 调用方**要求**过接入（无论成功与否）：区分「从未接入」与「接入失败」。
        bool                                     admission_required = false;

        hgl::ValueArray<Entry *> entries;

        /// 代际句柄槽表（P2-2）：跨帧引用图元资产必须持句柄，不得持裸指针。
        GenerationalSlotMap<PrimitiveAssetTag, scene::PrimitiveAsset> slot_map;

        /// 消费者份额（c43b，非拥有）。为空 ⇒ 份额机制未接线，行为与接入前一致。
        ResourceHolderRegistry<PrimitiveAssetTag> *holders_ = nullptr;

        /// 已受理、尚未执行完的单条退休请求（小表：只在显式淘汰/关闭时使用）。
        ValueArray<PrimitiveHandle> retire_requests_;

        /// 借用扣留的条目（c43b，判据于 c43c 修正）
        ///
        /// **为什么必须单独记**：槽表扣留的是 `&entry->asset`（`Entry` 的内嵌成员），
        /// 它只保证成员地址不被复用，**不保活 `Entry` 本身**。
        ///
        /// **判据（不可再改回「失效句柄查借用数」）**：条目只在其身份**仍然存活**时
        /// 进入本表（`SettleEntry` 先查 `BorrowCountOf`，非零才登记，且此刻不失效
        /// 身份）。因此 `BorrowCountOf(handle)` 在本表内始终有意义；一旦身份被
        /// `ReleaseSlot` 的 `DeferredUses` 失效，该查询恒返回 0，绝不能再用于判活。
        /// 收割（`ReapDeferredEntries`）在借用归零后才走同一个结算入口。
        struct DeferredEntry
        {
            Entry *         entry   = nullptr;
            PrimitiveHandle handle;

            /// 身份已失效却仍有借用（判定与槽表不一致的异常路径）：借用计数不可信，
            /// 只能保活并计入残留。正常流程恒为 false。
            bool            identity_dead = false;
        };

        ValueArray<DeferredEntry> deferred_entries_;

        /// 清表时有借用在身 ⇒ 不能立刻 `InvalidateAll()`（那会让身份失效、
        /// 借用判活失真），推迟到延迟表收敛为空时再作废剩余身份（含在途预留）。
        bool invalidate_on_drain_ = false;

    private:

        Entry *FindEntry(const U8String &resource_id)const;

        /// 身份 → 条目（退休路径用；O(n)，只在显式淘汰时调用）。
        Entry *FindEntryByHandle(const PrimitiveHandle handle)const;

        /// 该身份是否已进入延迟表（只判活，不改状态）。
        bool IsDeferred(const PrimitiveHandle handle) const noexcept;

        /// 摘掉条目在依赖图上的全部出边（幂等）。
        void DetachEdge(Entry *entry);

        /// 摘边 + 从拥有型表摘除 + 恰好销毁一次。
        void DestroyEntry(Entry *entry);

        /// 结算结论：只有 `Destroyed` 才是「本次真正销毁」。
        enum class SettleOutcome : uint8
        {
            Retained = 0,   ///< 责任仍在本表（份额未归 / 槽位释放失败），可重试
            Deferred,       ///< 责任已移交延迟表，等借用归零
            Destroyed,      ///< 条目已摘边并销毁
        };

        /// 结算借用已归还的延迟条目（先摘边、再销毁）；返回本次真正销毁的条目数。
        uint32 ReapDeferredEntries();

        /**
         * 按槽表三态结算一条条目。
         *
         * 判定顺序**不得调整**：
         *   1. 仍有借用（身份此刻必须仍存活）⇒ 登记到延迟表，不失效身份、不摘边；
         *   2. 无借用 ⇒ `ReleaseSlot`：`Released` 摘边销毁；`Failed`（身份仍活，
         *      例如空闲表预留失败）**责任保留**，返回 false 等重试；身份已不可解析
         *      时才可在 `closing_all` 下销毁。
         *
         * `DeferredUses` 在此入口不可达（已先判借用）；若仍出现，说明判定与槽表
         * 状态不一致，按 fail-closed 保留条目并记残留，绝不销毁。
         *
         * @param closing_all true = 整表关闭（身份已不可解析的条目可销毁）；
         *        false = 单条退休（失败必须保留责任重试）。
         * @return `Destroyed` = 已摘边销毁；`Deferred` = 责任移交延迟表；
         *         `Retained` = 责任仍在本表，必须重试。
         */
        SettleOutcome SettleEntry(Entry *entry, bool closing_all);

        /// 统一入表点：维护 `entries` 与句柄槽表的一致性（禁止两处各加一次）
        ///
        /// 两阶段登记（rh2-registry-commit）：身份预留 + 提交全部成功后才入表。
        /// 返回 false ⇒ 条目没有入表也没有句柄，所有权仍在调用方手里。
        ///
        /// rh4-pc-3：绑定了依赖图且 `entry->geometry_handle` 有效时，几何依赖边与
        /// 身份在**同一次事务**里预留/提交；边预留或提交被否决 ⇒ 整条拒绝，
        /// 绝不留「有身份但没有依赖边」的半条目。
        bool RegisterEntry(Entry *entry);

        /// 把规约装配成一条 Entry（几何 + 配方全部解析成功才算数）
        Entry *BuildEntry(const scene::PrimitiveAssetSpec &spec,const U8String &resource_id);

    public:

        scene::PrimitiveAssetRegistry()
        {
            // R1：本注册器是一个独立的注册域（跨表/重建后身份必须可区分）。
            slot_map.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Primitive)));
        }
        ~PrimitiveAssetRegistry();

        scene::PrimitiveAssetRegistry(const scene::PrimitiveAssetRegistry &)=delete;
        scene::PrimitiveAssetRegistry &operator=(const scene::PrimitiveAssetRegistry &)=delete;

    public:

        void SetSources(scene::GeometryAssetRegistry *geo,
                        hgl::mtl::MaterialRecipeRegistry *recipe)
        {
            geometry_registry=geo;
            recipe_registry=recipe;
        }

        bool IsReady()const{return geometry_registry&&recipe_registry;}

        /**
         * @brief 绑定跨域依赖图（rh4-pc-3）。不拥有；传 nullptr 解绑。
         *
         * 必须在装配任何条目**之前**绑定：已入表的条目不会补登记边。
         * 图由 `GraphicsContext` 持有，寿命长于本表与几何表。
         *
         * @return false = 已要求绑定但没能取得图寿命信标：本表保持未绑定并记下
         *         「准入已被要求」，后续装配不得在没有准入权威的情况下登记边。
         *         调用方必须据此报告，不能把它当成「不需要依赖边」。
         */
        bool SetDependencyGraph(ResourceDependencyGraph *graph)
        {
            if(!graph)
            {
                dependency_graph  = nullptr;
                admission_required = false;
                return true;
            }

            admission_required = true;
            dependency_graph   = nullptr;

            if(!graph_admission.Bind(*graph))
                return false;

            dependency_graph = graph;
            return true;
        }

        /// 是否已取得可证明的依赖图寿命（未绑定或绑定失败均为 false）。
        bool HasDependencyAdmission()const{return dependency_graph&&graph_admission.IsBound();}

        /// 是否被要求接入依赖准入却没拿到证明。
        bool IsDependencyAdmissionRequired()const{return admission_required;}

        ResourceDependencyGraph *GetDependencyGraph()const{return dependency_graph;}

    public:     // 装配入口

        /**
         * @brief 按 `*.primitive.toml` 路径取（无则建）。
         *
         * 规约里的 `geometry` 相对路径按**该 TOML 文件所在目录**解析 —— 与
         * `*.recipe.toml` 里纹理路径的约定一致：资产搬到别处不必改内容。
         */
        scene::PrimitiveAsset *GetOrLoad(const OSString &filename);

        /// 按内存规约建（同名去重）。
        scene::PrimitiveAsset *GetOrCreate(const scene::PrimitiveAssetSpec &spec);

        /// 登记运行时图元（如示例运行时 Geometry + 内联配方）。
        /// 几何必须已由 `GeometryAssetRegistry` 托管（或自带仍有效的几何句柄）；
        /// 未在配方注册表中的内联配方由本表复制并持有其生命周期。
        /// 同 ID 同内容幂等返回既有句柄；同 ID 不同内容按冲突拒绝并返回无效句柄。
        PrimitiveHandle RegisterRuntimeAsset(const scene::PrimitiveAsset &asset, const U8String &resource_id);

    public:     // 查询

        int GetCount()const{return entries.GetCount();}

        /// 按索引取绑定结果（越界返回 nullptr）
        const scene::PrimitiveAsset *GetAt(const int index)const;

        /// 按资源身份查（`prmfile:<path>` / `prm:@<name>`）
        const scene::PrimitiveAsset *FindByUri(const U8String &resource_id)const;

    public:     // 代际句柄（P2-2）

        using HandleSlotMap = GenerationalSlotMap<PrimitiveAssetTag, scene::PrimitiveAsset>;
        using PrimitiveBorrow = ResourceBorrow<PrimitiveAssetTag, scene::PrimitiveAsset>;

        //
        // 跨帧持有 `const PrimitiveAsset*` 在本表 `Clear()` 后悬空。生产消费只经
        // `BorrowPrimitive()`：借用在归还前保证载荷不被物理回收，句柄在 `Clear()` /
        // 设备换代后确定地解析失败 ⇒ 消费方 fail-closed。`Resolve()` 只做诊断/装配
        // 窥探（不取租约）。内联资产（成员自持的 `PrimitiveAsset`）不走本表，仍由
        // 调用方按所有权约定保证寿命，见 `GeometryData::PrimitiveAssetView` 的说明。

        /// 带租约的短借用（生产唯一解析入口，rh4-pc-4d）。失败时 `Get()` 为 nullptr。
        ///
        /// 已受理退休（含已转入延迟表）的身份**拒绝新借用**：此时条目只剩
        /// 「等最后一次借用归还」这一个命运，再借进来只会无限延长收割。
        PrimitiveBorrow BorrowPrimitive(const PrimitiveHandle handle)
        {
            if (!handle.IsValid() || IsClosing(handle))
                return PrimitiveBorrow();

            return PrimitiveBorrow::Borrow(slot_map,handle);
        }

        /**
         * 既有份额持有者的借用（R3-a）。
         *
         * 受理退休后必须关闭「新消费者准入」，但**已持份额**的持有者在本轮内仍需
         * 读取图元（几何、包围盒、材质）。旧实现把两者合成一个门，导致实体在退休
         * 等待期内直接失去读取能力。
         *
         * 资格用份额本身证明：份额有效且对应同一身份才放行。无凭据的普通句柄
         * 仍走 `BorrowPrimitive()` 的关闭门，不能绕过退休准入。
         */
        PrimitiveBorrow BorrowPrimitiveForShare(const PrimitiveHandle handle,
                                                const ResourceHolderShare<PrimitiveAssetTag> &share)
        {
            if (!handle.IsValid() || !share.IsValid())
                return PrimitiveBorrow();

            // 身份必须一致：句柄自带注册域，跨表份额不会误命中。
            if (!(share.GetHandle() == handle))
                return PrimitiveBorrow();

            return PrimitiveBorrow::Borrow(slot_map,handle);
        }

        /// 由句柄窥探资产（仅诊断/装配，不取租约）；失效（已 Clear / 设备换代 / 非本表）返回 nullptr。
        scene::PrimitiveAsset *Resolve(const PrimitiveHandle handle)
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        const scene::PrimitiveAsset *Resolve(const PrimitiveHandle handle) const
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        /// 由资产反查句柄；不在表中返回无效句柄。
        PrimitiveHandle HandleOf(const scene::PrimitiveAsset *asset) const
        {
            return slot_map.FindHandle(asset);
        }

        GenerationalSlotMap<PrimitiveAssetTag, scene::PrimitiveAsset>::Stats GetHandleStats() const
        {
            return slot_map.GetStats();
        }

    public:     // 份额与单条退休（c43b）

        /// 注入份额注册表（非拥有）。重复调用幂等；为空 ⇒ 份额机制未接线。
        void SetHolders(ResourceHolderRegistry<PrimitiveAssetTag> *holders) noexcept
        {
            holders_ = holders;
        }

        /// 该身份是否仍有在世份额（未注入注册表 ⇒ false，不声称有证据）。
        bool HasShares(const PrimitiveHandle handle) const noexcept
        {
            return holders_ && handle.IsValid() && holders_->HasAny(handle);
        }

        /// 该身份当前的在世份额数（未注入 / 无效 ⇒ 0）。
        uint32 ShareCount(const PrimitiveHandle handle) const noexcept
        {
            return (holders_ && handle.IsValid()) ? holders_->Count(handle) : 0u;
        }

        /// 该身份是否已受理退休（准入已关闭、等待执行）。
        ///
        /// 延迟表中的条目同样算「已受理」—— 它们的退休责任已从请求表移交给
        /// 延迟表，但准入必须保持关闭，否则新借用会让收割永远等不到归零。
        bool IsClosing(const PrimitiveHandle handle) const noexcept
        {
            if (!handle.IsValid())
                return false;

            for (int i = 0; i < retire_requests_.GetCount(); ++i)
                if (retire_requests_[i] == handle)
                    return true;

            return IsDeferred(handle);
        }

        /**
         * 发行一份份额；未注入注册表 / 身份不可解析 / 已受理退休 ⇒ 失败（fail-closed）。
         *
         * 无退休意图的最后归还只留下 `pending_return` 占位（本表**不装**最后归还
         * 钩子：归零不代表管理侧决定销毁），因此发行前必须先撤销该占位，否则
         * 解绑后重新持有同一图元会永久失败。
         */
        bool AcquireShare(const PrimitiveHandle handle,
                          ResourceHolderShare<PrimitiveAssetTag> &out_share)
        {
            if (!holders_ || !handle.IsValid() || IsClosing(handle))
                return false;

            if (!slot_map.IsAlive(handle))
                return false;

            if (holders_->HasPendingReturn(handle))
            {
                if (IsClosing(handle))
                    return false;

                holders_->WithdrawPendingReturn(handle);
            }

            const HolderAcquireStatus status = holders_->Acquire(handle, out_share);

            if (status == HolderAcquireStatus::Capacity)
            {
                // R3-b：容量耗尽不得静默变成"绑定失败却没人知道"。占用大头通常是
                // 历史占位；泵会清理，日志把两个计数一起打出便于归因。
                const auto stats = holders_->GetStats();
                MLogErrorF(ECSCore,"[PrimitiveAssetRegistry] 份额容量耗尽：live={} pending={}；调用方将拿不到绑定保护（等待帧泵清理占位后重试）",
                          stats.live_shares, stats.pending_returns);
            }

            return status == HolderAcquireStatus::Ok;
        }

        /**
         * 受理一次单条退休请求（只关准入，不同步销毁）。
         *
         * 执行由 `PumpRetirement()` 推进：仍有份额 ⇒ 等待；仍有借用 ⇒ 条目转入
         * 推迟表（连同依赖边保活）；两者都没有才摘边销毁。这样调用方可以在
         * 任意上下文（含份额归还栈）安全地发起请求，不会重入销毁。
         */
        RetireAcceptStatus RequestRelease(const PrimitiveHandle handle)
        {
            if (!handle.IsValid() || !slot_map.IsAlive(handle))
                return RetireAcceptStatus::RejectedInvalid;

            if (IsClosing(handle))
                return RetireAcceptStatus::AlreadyPending;

            if (retire_requests_.Add(handle) < 0)
                return RetireAcceptStatus::RejectedCapacity;

            return RetireAcceptStatus::Accepted;
        }

        /// 待执行退休请求数（诊断/关闭报告用）。
        uint32 PendingRetirementCount() const noexcept
        {
            return static_cast<uint32>(retire_requests_.GetCount());
        }

        /// 租借中但已推迟销毁的条目数（诊断用）。
        uint32 DeferredEntryCount() const noexcept
        {
            return static_cast<uint32>(deferred_entries_.GetCount());
        }

        /// 推进单条退休；返回本次真正销毁的条目数。
        uint32 PumpRetirement();

    public:     // 清域（R3-E）

        /**
         * 准入关闭句柄域：走 `TryClose`，而不是等析构里的违约兜底。
         *
         * `Clear()` 只让句柄失效并销毁条目，**不关闭域**；域此前一直由
         * `~GenerationalSlotMap` 兜底关闭，那条路径不做任何占用准入，于是
         * 「还有借用没归还」也会被静默关掉并记一次违约。本方法把准入判定
         * 提前到设备关闭协议的清域阶段，让占用如实阻塞关闭。
         *
         * 幂等：已准入关闭过返回 `AlreadyClosed`（同样算成功）。
         * `out_blockers` 非空时回填占用归因（成功与阻塞路径都会写）。
         *
         * @param graph 依赖图；nullptr = 不普查跨域依赖租约，只按表内占用判定
         */
        HandleSlotMap::CloseResult CloseHandles(const ResourceDependencyGraph *graph = nullptr,
                                                HandleSlotMap::CloseBlockers *out_blockers = nullptr)
        {
            return slot_map.TryClose(graph,out_blockers);
        }

        /// 只读占用普查（不进入 Closing，不改任何状态）。
        void SampleHandleOccupancy(HandleSlotMap::CloseBlockers &out,
                                   const ResourceDependencyGraph *graph = nullptr) const
        {
            out = slot_map.PeekCloseBlockers(graph);
        }

        /// 本域是否由准入关闭（而非违约兜底）。
        bool HandlesClosedViaAdmission() const { return slot_map.ClosedViaAdmission(); }

        /// 句柄域身份（0 = 尚未建域）。
        uint64 GetHandleDomain() const { return slot_map.GetDomain(); }

    private:

        /**
         * 清空条目：逐条走 `SettleEntry` 三态结算。
         *
         * 语义边界（c43c 修正）：
         *   · 仍有消费者份额的条目**保留**并记入待退休簿，由后续 `PumpRetirement()`
         *     在份额归还后收敛 —— 不得静默销毁别的世界还在用的资产；
         *   · 仍有借用的条目保留身份、登记延迟表，**不得** `InvalidateAll()`
         *     （失效会让借用判活失真，正是此前提前销毁的根因）；
         *   · 表内条目全部结清后才作废剩余身份（含在途预留）。
         *
         * 本方法**不关闭域**（准入关闭仍由 `CloseHandles` / 设备关闭协议负责）。
         *
         * 私有：清表会让所有在册条目的身份失效，是关闭期仲裁动作。业务层若能在任意
         * 时刻调用，等于给自己一个「悄悄端掉别人资产」的入口。
         */
        void Clear();

        friend class GraphicsContext;

        /// 测试专用访问器（定义在 src/ecs/tests/LifecycleTestAccess.h）。
        /// 生产/业务层不可见：`Clear()` 必须是关闭仲裁的专属动作。
        friend struct PrimitiveAssetRegistryTestAccess;
    };//class PrimitiveAssetRegistry
}//namespace hgl::scene
