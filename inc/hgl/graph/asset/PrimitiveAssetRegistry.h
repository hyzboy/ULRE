#pragma once

#include <hgl/graph/asset/PrimitiveAsset.h>
#include <hgl/graph/asset/PrimitiveAssetSpec.h>
#include <hgl/graph/core/AssetAdmissionGate.h>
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
    namespace graph
    {
        class GeometryAssetRegistry;
    }

    namespace graph::mtl
    {
        class MaterialRecipeRegistry;
    }
}

namespace hgl::graph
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
    class PrimitiveAssetRegistry : public AssetAdmissionGate
    {
    private:
        struct Entry
        {
            PrimitiveAsset                  asset;      ///<对外可见的绑定
            hgl::ValueArray<PrimitiveVariant> variants; ///<装配期变体来源；asset 构造时复制进自持存储(rh4-pc-4f)，不再裸借本数组
            OSString                        source_path;///<来源 `.primitive.toml`(可为空)
            U8String                        resource_id;

            /// 本条目的权威身份（提交成功后回填）；摘出边时按它定位 dependent。
            PrimitiveHandle                 handle;

            /// 装配时解析到的几何身份；登记依赖边的 dependency 端。
            GeometryHandle                  geometry_handle;
        };

        GeometryAssetRegistry *                 geometry_registry = nullptr;
        hgl::graph::mtl::MaterialRecipeRegistry *recipe_registry = nullptr;

        /// 跨域依赖图（rh4-pc-3）。不拥有；nullptr = 不登记依赖边（接入前行为）。
        ResourceDependencyGraph *               dependency_graph = nullptr;

        /// 图寿命证明：没有它就解引用图等于赌博（登记边会被别的线程关闭/析构打断）。
        ResourceUnloadAdmission                  graph_admission;

        /// 调用方**要求**过接入（无论成功与否）：区分「从未接入」与「接入失败」。
        bool                                     admission_required = false;

        hgl::ValueArray<Entry *> entries;

        /// 代际句柄槽表（P2-2）：跨帧引用图元资产必须持句柄，不得持裸指针。
        GenerationalSlotMap<PrimitiveAssetTag, PrimitiveAsset> slot_map;

        /// 消费者份额（c43b，非拥有）。为空 ⇒ 份额机制未接线，行为与接入前一致。
        ResourceHolderRegistry<PrimitiveAssetTag> *holders_ = nullptr;

        /// 已受理、尚未执行完的单条退休请求（小表：只在显式淘汰/关闭时使用）。
        ValueArray<PrimitiveHandle> retire_requests_;

        /// 借用扣留的条目（c43b）。
        ///
        /// **为什么必须单独记**：槽表扣留的是 `&entry->asset`（`Entry` 的内嵌成员），
        /// 它只保证成员地址不被复用，**不保活 `Entry` 本身**。若此时 `delete entry`，
        /// 借用归还后的消费方（以及槽表的推迟表）就还拿着一个已释放地址。
        /// 因此身份失效但借用未归的条目必须连同其 `primitive.geometry` 出边一起保活，
        /// 直到最后一次借用归还，才摘边并销毁。
        struct DeferredEntry
        {
            Entry *         entry  = nullptr;
            PrimitiveHandle handle;
        };

        ValueArray<DeferredEntry> deferred_entries_;

    private:

        Entry *FindEntry(const U8String &resource_id)const;

        /// 身份 → 条目（退休路径用；O(n)，只在显式淘汰时调用）。
        Entry *FindEntryByHandle(const PrimitiveHandle handle)const;

        /// 摘掉条目在依赖图上的全部出边（幂等）。
        void DetachEdge(Entry *entry);

        /// 摘边 + 从拥有型表摘除 + 恰好销毁一次。
        void DestroyEntry(Entry *entry);

        /// 结算借用已归还的推迟条目（先摘边、再销毁）。
        void ReapDeferredEntries();

        /**
         * 按槽表三态结算一条条目。
         *
         * @param closing_all true = 整表关闭（随后会 `InvalidateAll()`，因此 `Failed`
         *        且无借用时也可销毁）；false = 单条退休（`Failed` 必须保留责任重试）。
         * @return true = 已结清（已销毁或已转入推迟表）；false = 必须保留并重试。
         */
        bool SettleEntry(Entry *entry, bool closing_all);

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
        Entry *BuildEntry(const PrimitiveAssetSpec &spec,const U8String &resource_id);

    public:

        PrimitiveAssetRegistry()
        {
            // R1：本注册器是一个独立的注册域（跨表/重建后身份必须可区分）。
            slot_map.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Primitive)));
        }
        ~PrimitiveAssetRegistry();

        PrimitiveAssetRegistry(const PrimitiveAssetRegistry &)=delete;
        PrimitiveAssetRegistry &operator=(const PrimitiveAssetRegistry &)=delete;

    public:

        void SetSources(GeometryAssetRegistry *geo,
                        hgl::graph::mtl::MaterialRecipeRegistry *recipe)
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
        PrimitiveAsset *GetOrLoad(const OSString &filename);

        /// 按内存规约建（同名去重）。
        PrimitiveAsset *GetOrCreate(const PrimitiveAssetSpec &spec);

    public:     // 查询

        int GetCount()const{return entries.GetCount();}

        /// 按索引取绑定结果（越界返回 nullptr）
        const PrimitiveAsset *GetAt(const int index)const;

        /// 按资源身份查（`prmfile:<path>` / `prm:@<name>`）
        const PrimitiveAsset *FindByUri(const U8String &resource_id)const;

    public:     // 代际句柄（P2-2）

        using HandleSlotMap = GenerationalSlotMap<PrimitiveAssetTag, PrimitiveAsset>;
        using PrimitiveBorrow = ResourceBorrow<PrimitiveAssetTag, PrimitiveAsset>;

        //
        // 跨帧持有 `const PrimitiveAsset*` 在本表 `Clear()` 后悬空。生产消费只经
        // `BorrowPrimitive()`：借用在归还前保证载荷不被物理回收，句柄在 `Clear()` /
        // 设备换代后确定地解析失败 ⇒ 消费方 fail-closed。`Resolve()` 只做诊断/装配
        // 窥探（不取租约）。内联资产（成员自持的 `PrimitiveAsset`）不走本表，仍由
        // 调用方按所有权约定保证寿命，见 `GeometryData::PrimitiveAssetView` 的说明。

        /// 带租约的短借用（生产唯一解析入口，rh4-pc-4d）。失败时 `Get()` 为 nullptr。
        PrimitiveBorrow BorrowPrimitive(const PrimitiveHandle handle)
        {
            return PrimitiveBorrow::Borrow(slot_map,handle);
        }

        /// 由句柄窥探资产（仅诊断/装配，不取租约）；失效（已 Clear / 设备换代 / 非本表）返回 nullptr。
        PrimitiveAsset *Resolve(const PrimitiveHandle handle)
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        const PrimitiveAsset *Resolve(const PrimitiveHandle handle) const
        {
            return slot_map.PeekForDiagnostics(handle);
        }

        /// 由资产反查句柄；不在表中返回无效句柄。
        PrimitiveHandle HandleOf(const PrimitiveAsset *asset) const
        {
            return slot_map.FindHandle(asset);
        }

        GenerationalSlotMap<PrimitiveAssetTag, PrimitiveAsset>::Stats GetHandleStats() const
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
        bool IsClosing(const PrimitiveHandle handle) const noexcept
        {
            if (!handle.IsValid())
                return false;

            for (int i = 0; i < retire_requests_.GetCount(); ++i)
                if (retire_requests_[i] == handle)
                    return true;

            return false;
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

            return holders_->Acquire(handle, out_share) == HolderAcquireStatus::Ok;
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

    public:

        /// 清空条目：先摘掉每条条目在依赖图里的出边，再让身份失效并销毁。
        /// 顺序不可换 —— 先销毁的话，摘边所需的 dependent 身份已经无从取回。
        void Clear();
    };//class PrimitiveAssetRegistry
}//namespace hgl::graph
