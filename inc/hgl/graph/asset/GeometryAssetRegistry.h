#pragma once

#include <hgl/graph/asset/GeometryAsset.h>
#include <hgl/graph/asset/GeometryRetirement.h>
#include <hgl/graph/core/AssetAdmissionGate.h>
#include <hgl/sync/Atomic.h>
#include <hgl/type/ValueArray.h>

namespace hgl::graph
{
    class VulkanDevice;
    class BufferManager;
    class GeometryCreater;
    class DeviceQueue;

    /**
     * 几何资产注册器 —— 句柄表的**唯一真值**（对标 `TextureManager` 的纹理句柄表）。
     *
     * 归属：挂在 `GraphicsContext` 上（设备级），生命周期与设备对齐。
     * 它比任何世界/材质都活得久，因此 `PrimitiveAsset` / `GeometryData` 里的
     * `GeometryAsset*` 都是裸观察指针，不存在「世界先死、表还指向它」的悬垂。
     *
     * 两件事：
     * 1. **去重**：同一 `.geo.toml` / `.geo` 文件或同名内置几何体只创建一个句柄
     *    （按 `GeometryAsset::GetResourceId()` 归并），于是也只有一次读盘、一份 GPU buffer。
     * 2. **所有权**：句柄由本表 `delete`，句柄再 `delete` 自己的 `Geometry*`。
     *    **不要**再把这些 `Geometry*` 交给 `GeometryManager::Add`。
     *
     * 线程约定：全部接口只在主线程使用（GPU 创建与文件提交都有线程亲和性）。
     *
     * 关闭约定（R2-C）：本表混入 `AssetAdmissionGate`。
     * - 准入关闭后，**新建**句柄的入口返回 nullptr（已存在的句柄仍可查回，不重复建）；
     * - GPU 退休关闭后，`Clear()` 拒绝销毁任何句柄并记账，指针原样保留
     *   （O1 = `leak_and_report`：宁可泄漏并上报，也不在状态未证明的设备上销毁对象）。
     *   由于本表是 `GraphicsContext` 的值成员，这让「随宿主析构被动销毁」变成 inert。
     *
     * 退休约定（R4-b）：`BeginRetire()` 受理后，句柄**从 `assets` 移到 `retiring`**，
     * 于是所有只扫 `assets` 的消费者（`FindByUri` / `GetAssets` / 流送系统 / 收集阶段）
     * 结构上就看不到它了 —— 不需要在每个消费点补判断，也不会有新的正常路径日志。
     * 退休记录持有 `Geometry*` 与其全部池资源清单；池资源归还完之前，对象与记录都留在表里
     * （R4-c 把它换成按 GPU 证据分步推进的泵）。
     */
    class GeometryAssetRegistry : public AssetAdmissionGate
    {
    private:

        VulkanDevice *  device          = nullptr;      ///<不拥有
        BufferManager * buffer_manager  = nullptr;      ///<不拥有，可为空

        GeometryCreater *shared_creater = nullptr;      ///<不拥有，可为空（共享顶点池）

        /**
         * @brief 有界退休的提交时钟源（R5-c）。非拥有，可为空。
         *
         * 指向主图形队列的 `DeviceQueue`：`GetSubmitCount()` 是「已成功提交」计数，
         * `GetProvenCompletedSerial()` 是「已证明完成」水位线 —— 两者同域，正是
         * `ActiveRowPool::ReleaseDeferred` 的 R3-G 时钟契约要求的那个时钟。
         *
         * 为空 ⇒ 本注册表没有运行期凭据：`BeginRetire` 一律按 `UINT64_MAX`（pin）登记，
         * 泵也只接受关闭期的成对静默证据（旧行为）。
         *
         * 线程约定：由渲染层在主线程装配期设置一次（提前于任何退休）；设置后只读。
         */
        DeviceQueue *   retire_clock_queue = nullptr;

        ValueArray<GeometryAsset *> assets;             ///<句柄表(拥有)

        /// 退休记录表(拥有记录,间接拥有待销毁的句柄与 Geometry)。由 `PumpGeometryRetirement()` 消费。
        ValueArray<GeometryRetireRecord> retiring;

        // ── 泵的可观测计数（R4-c）。关闭报告只读这些标量，不再新增容器。 ──
        uint32_t retire_pump_rounds      = 0;   ///<泵被调用的轮次
        uint32_t retire_pump_released    = 0;   ///<走完并出表的记录数（累计）
        uint32_t retire_block_retire     = 0;   ///<⓪=PoolRetireClosed 而停步的记录次数（可恢复）
        uint32_t retire_block_pool       = 0;   ///<⓪=PoolMissing/PoolStale 而停步的记录次数（永久挂住）
        uint32_t retire_block_step       = 0;   ///<⓪放行但①~④某步失败（记一次）
        uint32_t retire_budget_hits      = 0;   ///<单帧预算被用满的次数（R5-d 成本护栏可观测）

        // ── 首版 pin 模式（R4-e，文档 452-455）。修1.2：这三个字段会被非主线程读到
        //    （引用归零线程调用 SingleAssetUnloadAllowed vs 主线程 OpenGeometryUnloadGate），
        //    因此用 hgl::atom<>；原子性只保证不撕裂，pin 判定的时序仍由关闭序列负责。──
        hgl::atom_bool   geometry_unload_gate_open {false}; ///<全覆盖前恒 false：单资产卸载/替换拒绝
        hgl::atom_uint32 refuse_single_unload      {0};     ///<被 pin 模式拒绝的单资产卸载次数
        hgl::atom_bool   single_unload_warned      {false}; ///<一次性告警（避免每帧刷屏）

    private:

        GeometryAsset * FindByResourceId(const U8String &resource_id)const;

        /// pin 模式的单资产卸载判据：放行返回 true；拒绝时计数并一次性告警后返回 false
        bool SingleAssetUnloadAllowed(const char *reason);

    public:

        GeometryAssetRegistry()=default;
        explicit GeometryAssetRegistry(VulkanDevice *dev,BufferManager *bm=nullptr);
        ~GeometryAssetRegistry();

        GeometryAssetRegistry(const GeometryAssetRegistry &)=delete;
        GeometryAssetRegistry &operator=(const GeometryAssetRegistry &)=delete;

    public:

        /// 绑定目标设备/缓冲管理器（`GraphicsContext::Initialize` 之后才拿得到）
        void SetTargets(VulkanDevice *dev,BufferManager *bm){device=dev;buffer_manager=bm;}
        VulkanDevice *  GetDevice       ()const{return device;}
        BufferManager * GetBufferManager()const{return buffer_manager;}

        /**
         * @brief 绑定共享顶点池创建器（`GeometryCreater(VertexDataManager*)` 那种）。
         *
         * 内置几何体默认走 `CreateGeometryFromSpec(device,bm,...)`，每个几何各建一套私有
         * VDM/缓冲。想让一批几何共享同一个 `VertexDataManager`（混合缓冲、合并批次等），
         * 就先把创建器绑上来，之后的 URI 创建会改走
         * `CreateGeometryFromSpec(creater,spec)` —— 此时**顶点布局由创建器决定**，
         * `format_override` 只影响句柄记录的 `GetVertexFormat()`。
         *
         * 生命周期：本表**不拥有**创建器。创建器必须比它所创建的几何活得久；
         * 卸载前调用 `SetSharedCreater(nullptr)` 只是解除绑定，不会回收已建的几何 ——
         * 顺序应当是先 `Clear()`（销毁几何），再销毁创建器。
         */
        void            SetSharedCreater(GeometryCreater *c){shared_creater=c;}
        GeometryCreater *GetSharedCreater()const{return shared_creater;}

        /**
         * @brief 绑定有界退休的提交时钟源（R5-c）。
         *
         * 传主图形队列的 `DeviceQueue`（渲染层在主线程装配期调用一次）。传 nullptr 解除绑定
         * ⇒ 退回「只在关闭静默点回收」的旧行为。本表**不拥有**该队列，队列必须比本表活得久。
         *
         * 为什么需要它：引用归零点（`GeometryAsset::OnUnloadPayload`）发生在任意线程、
         * 任何渲染上下文之外，那里拿不到提交序号。把时钟挂在设备级注册表上，让归零点
         * 只需读一次计数器就能把「最早可回收」绑定到 GPU 时间轴上。
         */
        void SetRetireClockQueue(DeviceQueue *queue){retire_clock_queue=queue;}
        DeviceQueue *GetRetireClockQueue()const{return retire_clock_queue;}

        /// 当前「已证明完成」水位线；未绑定时返回 0（= 没有运行期凭据）。
        uint64_t GetProvenCompletedEpoch()const;

    public:     // 装配入口

        /**
         * @brief 按 `.geo.toml` 或 `.geo` 路径取（无则建）句柄。
         *
         * - 路径以 `.toml` 结尾 ⇒ 解析规约后建句柄；
         * - 其它后缀 ⇒ 当成 `.geo` minipack 直接读盘。
         *
         * 同一个规范化路径只会得到一个句柄。
         */
        GeometryAsset * GetOrLoad(const OSString &filename,
                                  const GeometryVertexFormat *format_override=nullptr);

        /**
         * @brief 按内存里的规约建句柄（内置几何体走这条，创建即 `Resident`）。
         *
         * 去重键是 `GeometryAsset::GetResourceId()`：同名/同参数的内置请求复用同一个句柄。
         * 需要"每个实体一份独立几何"时用 `CreateUniqueFromSpec`。
         */
        GeometryAsset * GetOrCreateFromSpec(const GeometryAssetSpec &spec,
                                            const GeometryVertexFormat *format_override=nullptr);

        /// 强制新建（不查表），用于需要独立 GPU buffer 的场合
        GeometryAsset * CreateUniqueFromSpec(const GeometryAssetSpec &spec,
                                             const GeometryVertexFormat *format_override=nullptr);

        /**
         * @brief 按 `AssetURI` 取（无则建）句柄 —— 与纹理完全对称的定位入口。
         *
         * 接受的全部写法（类型段可省，省略时按 `AssetType::Geometry` 补齐）：
         *
         * ```
         * geo:builtin:cube            预设名（走 GeometryPresetLibrary）
         * geo:file:res/geo/x.geo.toml 规约文件或 .geo minipack
         * builtin:cube                「省略类型」形式，等价于第一行
         * file:res/geo/x.geo.toml     「省略类型」形式，等价于第二行
         * res/geo/x.geo.toml          裸路径（等价于 file:）
         * ```
         *
         * `builtin:` 走内存规约 ⇒ 创建即 `Resident`，没有流送窗口；
         * `file:` 走读盘 ⇒ 可能停在 `MetaOnly`/`Loading`，由渲染门禁拦截。
         *
         * 失败（预设不存在、规约非法、读盘失败）⇒ 返回 nullptr。
         */
        GeometryAsset * GetOrLoadURI(const OSString &uri,
                                     const GeometryVertexFormat *format_override=nullptr);

    public:     // 查询

        GeometryAsset * FindByUri(const U8String &resource_id)const{return FindByResourceId(resource_id);}

        /// 句柄表只读视图（流送系统逐帧扫描待办句柄用）
        const ValueArray<GeometryAsset *> & GetAssets()const{return assets;}        /// 尚未就绪且未在途的句柄数（诊断用）
        int GetPendingCount()const;

        /// 已就绪句柄数（诊断用）
        int GetResidentCount()const;

    public:     // 生命周期

        /// 销毁全部句柄（含其 Geometries）。设备销毁前必须调用。
        void Clear();

        /**
         * @brief 受理一个句柄的退休（批次 R4 ②③）。
         *
         * 做四件事，任何一步失败都不留下「半移交」状态：
         * 1. 闸门检查（先 `RetireAllowed`，再 R4-e pin 模式的单资产卸载门禁）—— 不通过就记账
         *    并返回 false，句柄原样留在 `assets`；
         * 2. `DetachGeometryForRetire()`：句柄交出 `Geometry*` 并置 `closing`；
         * 3. `Geometry::DetachRetirePayload()`：池资源清单移交给记录，对象字段清空；
         * 4. 句柄从 `assets` 移到 `retiring`（对所有查找/遍历入口立刻不可见），随后立即推进一次。
         *
         * 幂等：句柄已在退休流程中 ⇒ 直接返回 true，绝不重复快照（重复快照会把已归还的
         * 行号再记一次，等于让同一行号被两个所有者归还）。
         *
         * @param reason 仅用于拒绝时的日志（不进入记录，记录必须保持 POD）
         */
        bool BeginRetire(GeometryAsset *asset,const char *reason);

        /**
         * @brief 证据闸门放行的分步泵（R4-c）。尽量推进所有退休记录，走完的出表。
         *
         * 每条记录先过 ⓪（注册表存在、实例代一致、凭据充足），不通过就整条原样挂住，
         * 一个字节都不归还；`BeginRetire` 与 `Clear` 都会调用它。
         *
         * @param max_records 单次推进的记录数上限（R5-d 成本护栏）。到上限即停，
         *        剩下的留到下一帧；默认 `INT_MAX` = 不限（`BeginRetire` / 关闭排空用）。
         * @return 本轮出表的记录数
         */
        int PumpGeometryRetirement(int max_records = INT_MAX);

        /// 退休记录数（诊断/关闭报告用；非 0 表示还有池资源没还完）
        int GetRetiringCount()const{return retiring.GetCount();}

        /// 退休记录只读视图（关闭报告按 `LastGate()` 汇总残留原因）
        const ValueArray<GeometryRetireRecord> & GetRetiringRecords()const{return retiring;}

        int GetRetirePumpRounds()   const{return (int)retire_pump_rounds;}
        int GetRetirePumpReleased() const{return (int)retire_pump_released;}

        /// 还可恢复的挂住次数（退休位未开）
        int GetRetireBlockRetire()  const{return (int)retire_block_retire;}

        /// 永久挂住的次数（注册表缺失或已换代）
        int GetRetireBlockPool()    const{return (int)retire_block_pool;}

        /// ⓪ 放行但归还本身失败的次数
        int GetRetireBlockStep()    const{return (int)retire_block_step;}

        /// 单帧记录预算被用满的次数（>0 表示泵在分摊，不是卡住）
        int GetRetireBudgetHits()   const{return (int)retire_budget_hits;}

        // ── 单资产卸载门禁（R4-e 引入，R5-d2 改为「时钟驱动」）──────────────────────
        //
        // 口径（R5-d2 更新）：门禁的解除条件不再是「帧事务覆盖已证明」，而是
        // **「退休时钟已绑定图形队列」**。理由是可判定的：
        // - 没有时钟 ⇒ `BeginRetire` 只能登记 `UINT64_MAX` ⇒ 记录只能等关闭静默点，
        //   此时允许卸载只会产生「受理了却永远还不掉」的记录（对外仍是泄漏）；
        // - 有时钟 ⇒ 每条记录都带 `submit + kGeometryRetireEpochDelay` 的有界阈值，
        //   泵只在 `GetProvenCompletedSerial() >= 阈值` 时推进，回收只发生在
        //   同一水印之后 ⇒ 卸载的安全性由 GPU 完成证据直接支撑，不依赖帧事务覆盖。
        // 因此解除点是 `WorldRenderRunner::PumpRetirementAfterSubmit`（绑定时钟之后），
        // 且队列消失（RT 重建期间）会立刻退回 pin。`GraphicsContext` / `GeometryAsset`
        // 仍然**不得**解除（它们拿不到时钟，也没有资格声称证据）。
        //
        // 覆盖面：本类是单资产退休的唯一咽喉。`GeometryAsset::OnUnloadPayload`（负载卸载）
        // 是 `BeginRetire` 的唯一生产调用者，而引用归零策略是 `KeepMetaUnloadPayload`
        // （`GeometryAsset.cpp:18`）⇒ 「引用归零」与「显式卸载/替换」两条入口都收敛到这里。
        //
        // 关闭路径不需要豁免：`Clear()` / `~GeometryAssetRegistry()` 直接 delete 句柄，
        // 不经 `BeginRetire`；句柄析构另有 `IsGPURetireOpen()` 兜底（R4-pre-a）。

        /// 门禁是否仍拒绝单资产卸载（默认 true = 拒绝，时钟未绑定前的安全侧）
        bool IsGeometryUnloadGateClosed()const{return !geometry_unload_gate_open.load();}

        /// 被门禁拒绝的单资产卸载次数（关闭报告 / 契约用）
        int GetRefusedSingleUnloadCount()const{return (int)refuse_single_unload.load();}

        /**
         * @brief 解除单资产卸载门禁（**只**在退休时钟已绑定时调用）。
         *
         * 生产调用者是 `WorldRenderRunner::PumpRetirementAfterSubmit`：它手上有主图形队列，
         * 先 `SetRetireClockQueue(queue)` 再调用本函数。没有队列时不得调用 ——
         * 那种情况下解除门禁只会让记录永远还不掉。
         */
        void OpenGeometryUnloadGate();

        /**
         * @brief 封缄仍在表里的退休记录：抹掉记录里的注册表指针并计入残留（O1 = leak_and_report）。
         *
         * 这是「retiring 非空 ⇒ 拒绝再碰 pool」的落地点：注册表随模块销毁后，任何路径都不得
         * 再按旧行号写池。封缄后 ⓪ 恒为 `PoolMissing` ⇒ 记录永久挂住，只由关闭报告说明。
         *
         * @param why 仅用于日志（可为空）
         * @return 被封缄的记录数
         */
        int SealOutstandingRetirements(const char *why);
    };//class GeometryAssetRegistry

    /**
     * @brief RAII 作用域：把共享顶点池创建器临时绑到注册器上，析构自动还原。
     *
     * 示例里创建器往往只是某个函数内的临时对象（`GeometryCreater pc(vdm);`），
     * 而注册器是设备级的，不能长期持有它。用本作用域包住「建几何」的那几行即可：
     *
     * ```cpp
     * GeometryCreater pc(vdm);
     * SharedCreaterScope scope(GetGeometryAssetRegistry(), &pc);
     * geom = GetGeometry("geo:builtin:cube");   // 写进共享顶点池
     * ```
     */
    class SharedCreaterScope
    {
    private:

        GeometryAssetRegistry * registry = nullptr;
        GeometryCreater *       previous = nullptr;

    public:

        SharedCreaterScope(GeometryAssetRegistry *reg,GeometryCreater *creater)
            :registry(reg)
            ,previous(reg?reg->GetSharedCreater():nullptr)
        {
            if(registry)
                registry->SetSharedCreater(creater);
        }

        ~SharedCreaterScope()
        {
            if(registry)
                registry->SetSharedCreater(previous);
        }

        SharedCreaterScope(const SharedCreaterScope &)=delete;
        SharedCreaterScope &operator=(const SharedCreaterScope &)=delete;
    };//class SharedCreaterScope
}//namespace hgl::graph
