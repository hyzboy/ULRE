#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/assets/GeometryAsset.h>
#include <hgl/scene/assets/GeometryRetirement.h>
#include <hgl/render/contracts/AssetAdmissionGate.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/sync/Atomic.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{

    class BufferManager;
    class GeometryCreater;

    class CredentialRetireBook;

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
     *    本表是几何的**唯一销毁权威**，其它容器不得再托管这些 `Geometry*`。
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
    class GeometryAssetRegistry : public ::hgl::render::AssetAdmissionGate
    {
    private:

        ::hgl::render::vulkan::Device *  device          = nullptr;      ///<不拥有
        BufferManager * buffer_manager  = nullptr;      ///<不拥有，可为空

        GeometryCreater *shared_creater = nullptr;      ///<不拥有，可为空（共享顶点池）

        /**
         * @brief 有界退休的提交时钟源（R5-c）。非拥有，可为空。
         *
         * 指向主图形队列的 `Queue`：`GetSubmitCount()` 是「已成功提交」计数，
         * `GetProvenCompletedSerial()` 是「已证明完成」水位线 —— 两者同域，正是
         * `ActiveRowPool::ReleaseDeferred` 的 R3-G 时钟契约要求的那个时钟。
         *
         * 为空 ⇒ 本注册表没有运行期凭据：`BeginRetire` 一律按 `UINT64_MAX`（pin）登记，
         * 泵也只接受关闭期的成对静默证据（旧行为）。
         *
         * ⚠ S1 起它**不再是可信时钟**：序号按 `Queue` 实例分域，而帧槽 / RT 重建会换
         * wrapper，所以绑定它并不能证明静默。默认不采信（见 `IsBoundedRetireEvidenceActive`）；
         * 保留字段只是为了 S3 换上真实提交凭据时不再改接线。绑定本身不解除卸载门禁。
         *
         * 线程约定：由渲染层在主线程装配期设置一次（提前于任何退休）；设置后只读。
         * 绑定的是一个**非拥有**指针，目标可能随 RT 重建先于本注册表失效 ⇒ 未开闸时不得解引用。
         */
        ::hgl::render::vulkan::Queue *   retire_clock_queue = nullptr;

        /**
         * @brief 凭据退休簿（S3）。非拥有，可为空。
         *
         * 全局卸载门禁恒关时，被单资产门禁拒绝的请求把句柄 park 到这里；渲染层在帧提交
         * 完成后拿同一份提交凭据逐条重放（`RetireGeometryAssetByCredential`）。
         * 簿里只存句柄，不存 token，也不持有任何 GPU 对象。
         */
        CredentialRetireBook *credential_retire_book = nullptr;

        /**
         * @brief 本次受理的 scoped 凭据。无效 token ⇒ 走旧路径（门禁照旧拒绝）。
         *
         * 只由 `RetireGeometryAssetByCredential` 在调用 `BeginRetire` 前后成对设置/清空，
         * 不是可长期持有的状态：它让**这一次**受理越过单资产门禁，并把 token 派生的有限
         * `ready_epoch` 与凭据一并写进退休记录。全局门禁标志不受它影响。
         */
        ::hgl::render::vulkan::GpuSubmissionToken pending_retire_credential;

        ValueArray<GeometryAsset *> assets;             ///<句柄表(拥有)

        /**
         * @brief 代际身份表（rh4-geometry-owner）。`assets` 仍是**所有权**真源，
         *        本表只负责「身份」：跨帧持有 `GeometryAsset*` 的消费方改为持有
         *        `GeometryHandle`，对象一旦被退休/清表，旧句柄确定地解析失败。
         *
         * 载荷是**非拥有**指针：登记的是既有堆对象，槽表不复制也不销毁它。
         */
        GenerationalSlotMap<GeometryAssetTag,GeometryAsset> slot_map;

        /// 退休记录表(拥有记录,间接拥有待销毁的句柄与 Geometry)。由 `PumpGeometryRetirement()` 消费。
        ValueArray<GeometryRetireRecord> retiring;

        /**
         * @brief 拒绝退休但设备状态未证明时可保活的几何（唯一所有者）。
         *
         * 只在 `!IsGPURetireOpen()` 时入表：此时销毁等于用析构赌设备状态。
         * 闸门开启后由 `PumpRetainedGeometry()` 统一销毁；析构时仍未清空 ⇒ 计入
         * 关闭报告的残留（O1 = leak_and_report）。这是「只记账不保存指针」的责任断点修复。
         */
        ValueArray<Geometry *> retained_geometry;

        // ── 泵的可观测计数（R4-c）。关闭报告只读这些标量，不再新增容器。 ──
        uint32_t retire_pump_rounds      = 0;   ///<泵被调用的轮次
        uint32_t retire_pump_released    = 0;   ///<走完并出表的记录数（累计）
        uint32_t retire_block_retire     = 0;   ///<⓪=PoolRetireClosed 而停步的记录次数（可恢复）
        uint32_t retire_block_pool       = 0;   ///<⓪=PoolMissing/PoolStale 而停步的记录次数（永久挂住）
        uint32_t retire_block_step       = 0;   ///<⓪放行但①~④某步失败（记一次）
        uint32_t retire_block_borrow     = 0;   ///<⓪=BorrowHeld 而停步的记录次数（借用归还后可恢复）
        uint32_t retire_budget_hits      = 0;   ///<单帧预算被用满的次数（R5-d 成本护栏可观测）

        // ── 首版 pin 模式（R4-e，文档 452-455）。修1.2：这三个字段会被非主线程读到
        //    （引用归零线程调用 SingleAssetUnloadAllowed vs 主线程 OpenGeometryUnloadGate），
        //    因此用 hgl::atom<>；原子性只保证不撕裂，pin 判定的时序仍由关闭序列负责。──
        hgl::atom_bool   geometry_unload_gate_open {false}; ///<全覆盖前恒 false：单资产卸载/替换拒绝
        hgl::atom_uint32 refuse_single_unload      {0};     ///<被 pin 模式拒绝的单资产卸载次数
        hgl::atom_bool   single_unload_warned      {false}; ///<一次性告警（避免每帧刷屏）

        // ── 跨域依赖准入（rh4-pc-3）──────────────────────────────────────────
        //
        // 图元资产在装配时把「我依赖这份几何」登记成权威持久边。几何卸载/退休前
        // 必须普查这些边：仍有依赖者 ⇒ `BlockedByDependents`，身份与载荷原样保留。
        // 没有这道普查，关闭顺序就是唯一的君子协定，运行期一次 `OnUnloadPayload`
        // 就能把仍被图元引用的几何拿走。
        //
        // 不拥有；nullptr = 未接入依赖图，普查恒放行（接入前行为，逐字不变）。
        ResourceDependencyGraph *dependency_graph = nullptr;
        ResourceUnloadAdmission  unload_admission;          ///<绑到上面那张图；未绑定时恒 InvalidTarget

        /// 调用方**要求**过接入（无论成功与否）：用于区分「从未接入」和「接入失败」。
        bool admission_required = false;

        hgl::atom_uint32 refuse_dependents {0};             ///<因仍有依赖者而被拒的单资产卸载次数

    private:

        GeometryAsset * FindByResourceId(const U8String &resource_id)const;

        /// pin 模式的单资产卸载判据：放行返回 true；拒绝时计数并一次性告警后返回 false
        bool SingleAssetUnloadAllowed(const char *reason);

        /// 两个构造入口共用的域绑定：本表是一个独立注册域，跨表旧句柄必须解析失败
        void InitHandleDomain();

        /**
         * @brief **唯一入表点**（rh4-geometry-owner）：同时维护 `assets` 与身份表。
         *
         * 两阶段登记（rh2-registry-commit）：容量预留 + 身份预留 + 提交全部成功后才入表。
         * 返回 false ⇒ 资产**没有**入表、也没有拿到句柄，所有权仍在调用方手里，
         * 调用方必须自行销毁；绝不能返回一个「表里查不到」的资产指针。
         */
        bool RegisterAsset(GeometryAsset *asset);

        /**
         * @brief 让一个资产的身份失效（退休/清表入口共用），并把槽表的三态结论原样交回。
         *
         * - `Released`：身份已失效且载荷已交出（含「从未入表」——所有权仍在调用方）⇒ 可以销毁；
         * - `DeferredUses`：身份已失效，但仍有借用在手 ⇒ **载荷被槽表扣留**，要等最后一次
         *   `ReturnBorrow` 才进 `pending_released`。调用方必须把对象转入退休记录并置
         *   `identity_deferred`，绝不能在借用持有期 delete；
         * - `Failed`：什么都没变（句柄仍 Alive，或空闲表预留失败）⇒ 调用方必须整体放弃本次移交。
         *
         * 忽略这个返回值就是 rh4-pc-2 修掉的缺陷本身：身份失效被当成「物理交还已完成」。
         */
        hgl::SlotReleaseResult InvalidateAssetIdentity(GeometryAsset *asset);

        /// 把「载荷未交还」的资产转入退休记录（`identity_deferred=true`），等借用归还后再销毁。
        void RetainDeferredAsset(GeometryAsset *asset);

        /**
         * @brief 拒绝退休的几何：设备可安全退休时就地销毁，否则保活入表。
         *
         * 与 `NoteRetireRefusal` 的区别：后者只记账，指针会随调用方返回而丢失。
         * 所有「关闭期迟到提交 / 重复提交 / 准入拒绝」分支必须走本入口。
         */
        void RetainRefusedGeometry(Geometry *geometry, const char *what);

        /// 设备已证明可退休时销毁全部保活几何；否则原样保留（可逐帧重入）。
        void PumpRetainedGeometry();

        friend class GeometryAsset;

        /**
         * @brief 接回槽表真正交还的载荷（`TakePendingReleased`），解除对应记录的 `identity_deferred`。
         *
         * 每轮泵的第一步。不接回来就销毁 = 借用期内 use-after-free；
         * 接回来不清位 = 记录永远停在 `BorrowHeld`。
         */
        void ReclaimDeferredIdentities();

    public:

        GeometryAssetRegistry(){InitHandleDomain();}
        explicit GeometryAssetRegistry(::hgl::render::vulkan::Device *dev,BufferManager *bm=nullptr);
        ~GeometryAssetRegistry();

        GeometryAssetRegistry(const GeometryAssetRegistry &)=delete;
        GeometryAssetRegistry &operator=(const GeometryAssetRegistry &)=delete;

    public:

        /// 绑定目标设备/缓冲管理器（`GraphicsContext::Initialize` 之后才拿得到）
        void SetTargets(::hgl::render::vulkan::Device *dev,BufferManager *bm){device=dev;buffer_manager=bm;}
        ::hgl::render::vulkan::Device *  GetDevice       ()const{return device;}
        BufferManager * GetBufferManager()const{return buffer_manager;}

        /**
         * @brief 绑定共享顶点池创建器（`GeometryCreater(GeometryBufferPool*)` 那种）。
         *
         * 内置几何体默认走 `CreateGeometryFromSpec(device,bm,...)`，每个几何各建一套私有
         * GeometryBufferPool/缓冲。想让一批几何共享同一个 `GeometryBufferPool`（混合缓冲、合并批次等），
         * 就先把创建器绑上来，之后的 URI 创建会改走
         * `CreateGeometryFromSpec(creater,spec)` —— 此时**顶点布局由创建器决定**，
         * `format_override` 只影响句柄记录的 `GetVertexFormat()`。
         *
         * 生命周期：本表**不拥有**创建器，创建器必须比它所创建的几何活得久。
         * 共享模式下的正确做法是把创建器绑定到一个**设备级持有**的顶点池
         * （`GeometryManager::CreateGeometryBufferPool`），并在创建几何后立刻用
         * `SharedCreaterScope` 解除绑定：
         *
         * ```cpp
         * GeometryBufferPool *pool = GetManager<GeometryManager>()->CreateGeometryBufferPool(fmt);
         * GeometryCreater creater(pool);
         * {
         *     SharedCreaterScope scope(registry, &creater);
         *     geo = GetGeometry("geo:builtin:cube");
         * }
         * ```
         *
         * 池由 `GeometryManager` 在关闭序列末尾销毁，几何先于它被清；因此业务层既不需要、
         * 也不允许调用 `Clear()` 来「配合」池的销毁顺序。`SetSharedCreater(nullptr)` 只解除绑定，
         * 不回收任何已建几何。
         */
        void            SetSharedCreater(GeometryCreater *c){shared_creater=c;}
        GeometryCreater *GetSharedCreater()const{return shared_creater;}

        /**
         * @brief 绑定有界退休的提交时钟源（R5-c）。
         *
         * 传主图形队列的 `Queue`（渲染层在主线程装配期调用一次）。传 nullptr 解除绑定
         * ⇒ 退回「只在关闭静默点回收」的旧行为。本表**不拥有**该队列，队列必须比本表活得久。
         *
         * 为什么需要它：引用归零点（`GeometryAsset::OnUnloadPayload`）发生在任意线程、
         * 任何渲染上下文之外，那里拿不到提交序号。把时钟挂在设备级注册表上，让归零点
         * 只需读一次计数器就能把「最早可回收」绑定到 GPU 时间轴上。
         */
        void SetRetireClockQueue(::hgl::render::vulkan::Queue *queue){retire_clock_queue=queue;}
        ::hgl::render::vulkan::Queue *GetRetireClockQueue()const{return retire_clock_queue;}

        /// 当前「已证明完成」水位线；未绑定时返回 0（= 没有运行期凭据）。
        uint64_t GetProvenCompletedEpoch()const;

        /**
         * @brief 绑定凭据退休簿（S3）。非拥有，可为空；传 nullptr 解除绑定。
         *
         * 绑定后，单资产门禁拒绝的请求不再丢失：句柄入簿等帧提交后的凭据重放。
         * 未绑定 ⇒ 拒绝就是拒绝（旧行为）。簿必须比本表活得久。
         */
        void SetCredentialRetireBook(CredentialRetireBook *book){credential_retire_book=book;}
        CredentialRetireBook *GetCredentialRetireBook()const{return credential_retire_book;}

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

        /// 仍需共享顶点池才能安全销毁的保留项（未清空的句柄 + 在途退休记录）。
        /// 关闭序列据此判断能否释放池：池先亡会让 GeometryBufferPool 持有的裸指针悬垂。
        int GetRetainedCount()const{return assets.GetCount() + retiring.GetCount() + retained_geometry.GetCount();}

        /// 拒绝退休而保活的几何数（关闭报告 / 诊断用）。
        int GetRetainedGeometryCount()const{return retained_geometry.GetCount();}

    public:     // 代际身份（rh4-geometry-owner）

        using HandleSlotMap = GenerationalSlotMap<GeometryAssetTag,GeometryAsset>;
        using GeometryBorrow = ResourceBorrow<GeometryAssetTag,GeometryAsset>;

        //
        // 本表**不提供**无租约的裸指针解析入口。`GetAssets()` / `FindByUri()` 返回的
        // 裸指针只在「同一次调用内、表未被改动」的前提下有效；跨帧持有必须换成
        // `GeometryHandle` + `BorrowGeometry()`：借用在归还前保证载荷不被物理回收，
        // 而句柄本身在退休/清表后确定地解析失败 ⇒ 消费方 fail-closed。

        /// 带租约的短借用（生产唯一解析入口）。失败时 `Get()` 为 nullptr。
        GeometryBorrow BorrowGeometry(const GeometryHandle handle)
        {
            return GeometryBorrow::Borrow(slot_map,handle);
        }

        /// 句柄此刻是否仍可解析（不取载荷、不计窥探）
        bool IsGeometryHandleAlive(const GeometryHandle handle)const
        {
            return slot_map.IsAlive(handle);
        }

        /// 由资产反查句柄；不在表中（含已退休）返回无效句柄。
        GeometryHandle HandleOf(const GeometryAsset *asset)const
        {
            return slot_map.FindHandle(asset);
        }

        /// 本表身份统计快照（遥测 / 契约用）
        HandleSlotMap::Stats GetHandleStats()const{return slot_map.GetStats();}

        /// 本表注册域身份（0 = 尚未建域）；外壳的活信标按它对账。
        uint64 GetHandleDomain()const{return slot_map.GetDomain();}

        /// 诊断/外壳适配的短程解析：句柄失效返回 nullptr。
        /// 指针只在「同一次调用内、表未改动」有效；跨帧必须 `BorrowGeometry()`。
        /// 实现放在 .cpp：头文件不得出现无租约窥探入口（GO-1 契约）。
        GeometryAsset *PeekGeometryAsset(const GeometryHandle handle);

    public:     // 跨域依赖准入（rh4-pc-3）

        /**
         * @brief 绑定跨域依赖图。不拥有；传 nullptr 解绑（解绑后普查恒放行）。
         *
         * 图由 `GraphicsContext` 持有，寿命长于本表与图元表。必须在任何卸载请求
         * 之前绑定，否则那段时间里的卸载没有依赖普查。
         *
         * @return false = 已要求绑定但没能取得图寿命信标：本表保持未绑定并记下
         *         「准入已被要求」，随后的普查一律 `InvalidTarget`（fail-closed）。
         *         调用方必须据此报告或中止接入，**不能**把它当成「没有依赖者」。
         */
        bool SetDependencyGraph(ResourceDependencyGraph *graph)
        {
            if (!graph)
            {
                // 显式解绑：恢复接入前行为。
                dependency_graph  = nullptr;
                admission_required = false;
                return true;
            }

            admission_required = true;
            dependency_graph   = nullptr;

            if (!unload_admission.Bind(*graph))
            {
                // 没有寿命证明就不保留裸指针：留着只会让调用方以为接入成功。
                MLogErrorF(ECSCore,"[GeometryAssetRegistry] 依赖图寿命信标绑定失败：卸载准入将 fail-closed");
                return false;
            }

            dependency_graph = graph;
            return true;
        }

        /// 是否已取得可证明的依赖图寿命（未绑定或绑定失败均为 false）。
        bool HasDependencyAdmission()const{return dependency_graph&&unload_admission.IsBound();}

        /// 是否被要求接入依赖准入却没拿到证明：此时普查必须拒绝。
        bool IsDependencyAdmissionRequired()const{return admission_required;}

        ResourceDependencyGraph *GetDependencyGraph()const{return dependency_graph;}

        /**
         * @brief 只读普查：这份几何此刻能不能被卸载/退休。不修改任何状态。
         *
         * - 未绑定图、资产为空、或资产从未入表（拿不到身份，也就不可能被依赖）
         *   ⇒ `Allowed`，与接入前行为一致；
         * - 仍有依赖者 ⇒ `BlockedByDependents`；
         * - 图自身异常（快照无效）⇒ `InvalidTarget`，调用方按拒绝处理（安全侧）。
         *
         * 身份级判定：比对的是依赖集合的条数**与指纹**，等量替换（解除一个、
         * 补上另一个）同样会被后续的 `CommitSet` 复检拒绝。
         */
        hgl::UnloadAdmission ProbeUnloadAdmission(const GeometryAsset *asset)const
        {
            // 已要求接入准入却没拿到图寿命证明：不能当成「没有依赖者」。
            if(admission_required&&!HasDependencyAdmission())
                return hgl::UnloadAdmission::InvalidTarget;

            if(!dependency_graph||!asset)
                return hgl::UnloadAdmission::Allowed;

            const GeometryHandle handle=slot_map.FindHandle(asset);

            if(!handle.IsValid())
                return hgl::UnloadAdmission::Allowed;

            hgl::UnloadAdmission result=hgl::UnloadAdmission::Allowed;
            unload_admission.PrepareSet(ResourceRef::Of(handle),result);
            return(result);
        }

        /// 因仍有依赖者而被拒的单资产卸载次数（关闭报告 / 契约用）
        int GetRefusedDependentsCount()const{return (int)refuse_dependents.load();}

    public:     // 清域（R3-E）

        /**
         * 准入关闭身份域：走 `TryClose`，而不是等析构里的违约兜底。
         * `Clear()` 只让句柄失效并销毁对象，**不关闭域**。
         * 幂等：已准入关闭过返回 `AlreadyClosed`（同样算成功）。
         */
        HandleSlotMap::CloseResult CloseHandles(const ResourceDependencyGraph *graph=nullptr,
                                                HandleSlotMap::CloseBlockers *out_blockers=nullptr)
        {
            return slot_map.TryClose(graph,out_blockers);
        }

        /// 只读占用普查（不进入 Closing，不改任何状态）
        void SampleHandleOccupancy(HandleSlotMap::CloseBlockers &out,
                                   const ResourceDependencyGraph *graph=nullptr)const
        {
            out=slot_map.PeekCloseBlockers(graph);
        }

    private:    // G-3：唯一入表点不再对业务层开放

        /**
         * @brief 接管一个**已在堆上构造、尚未入表**的几何资产（owner / 内联资产 / 测试入口）。
         *
         * 与两个 `GetOr*` 创建入口共用同一个 `RegisterAsset`：两阶段登记，失败不留半登记。
         * 返回 true ⇒ 所有权归本表（`Clear()` / `BeginRetire()` 负责销毁），调用方不得再 delete；
         * 返回 false ⇒ 资产**没有**入表也没有身份，所有权仍在调用方，必须自行销毁。
         *
         * 只接受堆对象：本表按裸指针 + 显式 delete 持有载荷，登记栈对象会在清表时二次销毁。
         *
         * G-3：本入口只服务「表外已构造好的载荷」这一合法缺口，生产路径走
         * `AdoptLoadedGeometry` / `GetOr*`。收为 private 后，测试经
         * `GeometryAssetRegistryTestAccess` 进入，业务层不再有第二条入表路。
         */
        bool RegisterOwnedAsset(GeometryAsset *asset){return RegisterAsset(asset);}

        friend struct GeometryAssetRegistryTestAccess;

    public:     // 生命周期

        /**
         * @brief **唯一合法的同步接管入口**：接收一份已构建好的 `Geometry`。
         *
         * 壳的创建、登记、装配与载荷提交全部在本表内完成；调用方只拿观察指针。
         * 每个失败分支都由本表处置，调用方**不得**再 delete 任何对象：
         * - 准入已关且设备可安全退休 ⇒ 就地销毁后到的几何；
         * - 准入已关且退休未开 ⇒ 保活并记账（O1 = leak_and_report），不赌设备状态；
         * - 壳装配失败 ⇒ 壳留在表内由表回收，几何就地销毁；
         * - 提交被拒 ⇒ 由 `GeometryAsset::CommitGeometry` 按同一闸门处置。
         *
         * @return 成功的观察指针；失败返回 nullptr。
         */
        Geometry * AdoptLoadedGeometry(::hgl::render::vulkan::Device *dev,BufferManager *bm,
                                       Geometry *geometry,
                                       const OSString &filename,
                                       const GeometryVertexFormat &format,
                                       const char *log_tag=nullptr);

        /**
         * @brief 接管一份**运行期构建**的 Geometry（无文件、无预设）。
         *
         * 与 `AdoptLoadedGeometry` 同一条所有权边界：壳由本表创建、载荷由句柄持有。
         * 顶点布局取自几何本身；`resource_id` 是去重身份（同身份保留先到的那份，
         * 后到的按退休闸门处置）。
         *
         * @return 成功的观察指针；失败返回 nullptr（载荷已由本表处置）。
         */
        Geometry * AdoptRuntimeGeometry(Geometry *geometry,
                                        const U8String &resource_id,
                                        const char *log_tag=nullptr);

        /**
         * @brief 接管一份**不参与去重**的运行期几何（模型实例、关卡节点等）。
         *
         * 每次调用创建一个独立句柄；所有权边界与 `AdoptRuntimeGeometry` 相同。
         */
        Geometry * AdoptUniqueRuntimeGeometry(Geometry *geometry,
                                              const char *log_tag=nullptr);

        /**
         * @brief 按裸几何指针找到所属句柄并受理退休（运行期几何的卸载入口）。
         *
         * @return true = 已受理（含推迟）；false = 不在本表内或闸门拒绝。
         */
        bool RetireRuntimeGeometry(Geometry *geometry,const char *reason=nullptr);

        /// 销毁全部句柄（含其 Geometries）。设备销毁前必须调用。
        /// 顺序固定：**逐条**让身份失效并按三态结论分流 —— 已交还的立即 delete，
        /// 仍被借用扣留的转入退休记录等归还（借用持有期绝不物理销毁）；
        /// 最后 `slot_map.InvalidateAll()` 兜住在途预留等不在 `assets` 里的槽位。
        /// 本方法**不关闭域**（清域走 `CloseHandles()`）。
        ///
        /// 非公开：整表清理是**宿主关闭仲裁**的职责，业务层不得调用。

    private:
        void Clear();

        friend class GraphicsContext;

        /// 测试专用访问器（定义在 src/ecs/tests/LifecycleTestAccess.h）。
        /// 生产/业务层不可见：`Clear()` 必须是关闭仲裁的专属动作。
        friend struct GeometryAssetRegistryTestAccess;

    public:

        /**
         * @brief 受理一个句柄的退休（批次 R4 ②③）。
         *
         * 做四件事，任何一步失败都不留下「半移交」状态：
         * 1. 闸门检查（先 `RetireAllowed`，再 R4-e pin 模式的单资产卸载门禁）—— 不通过就记账
         *    并返回 false，句柄原样留在 `assets`；
         * 2. 身份失效（`InvalidateAssetIdentity`）—— `Failed` ⇒ 整体拒绝，句柄原样留在 `assets`；
         *    `DeferredUses` ⇒ 继续移交，但记录置 `identity_deferred`，泵在借用归还前一律停步；
         * 3. `DetachGeometryForRetire()`：句柄交出 `Geometry*` 并置 `closing`；
         *    `Geometry::DetachRetirePayload()`：池资源清单移交给记录，对象字段清空；
         * 4. 句柄从 `assets` 移到 `retiring`（对所有查找/遍历入口立刻不可见），随后立即推进一次。
         *
         * 借用契约：`ResourceBorrow` 只保证**物理存活**，不阻止逻辑失效。移交后
         * `GeometryAsset` 与已移交的 `Geometry` 都由退休记录持有，在借用归还前不会被销毁；
         * 但句柄已不可解析，`asset->GetGeometry()` 也会变空 —— 借用者必须按失效处理。
         *
         * 幂等：句柄已在退休流程中 ⇒ 直接返回 true，绝不重复快照（重复快照会把已归还的
         * 行号再记一次，等于让同一行号被两个所有者归还）。
         *
         * @param reason 仅用于拒绝时的日志（不进入记录，记录必须保持 POD）
         */
        bool BeginRetire(GeometryAsset *asset,const char *reason);

        /**
         * @brief 凭据 scoped 退休入口（S3）。渲染层在帧提交完成后按句柄重放。
         *
         * 与 `BeginRetire` 的差别只有一处：本次受理携带一份**不可变提交 token**，
         * 于是单资产门禁对这一次放行，记录同时拿到凭据与由 `submit_serial` 派生的有限
         * `ready_epoch`。全局卸载门禁标志不动 —— 没有凭据的入口一律照旧拒绝。
         *
         * 归还仍要等完成证明：泵只有在 oracle 判定该 token `Complete` 后才推进 ⓪，
         * 所以「受理」与「归还」是两件事，受理不等于宣布 GPU 已静默。
         *
         * @param handle 目标几何句柄（必须可解析；借用只在本次调用内持有）
         * @param credential 本次帧提交的 token；无效 ⇒ 直接拒绝，不改任何状态
         * @param reason 仅用于拒绝时的日志
         * @return 是否受理成功（幂等：已在退休流程中返回 true）
         */
        bool RetireGeometryAssetByCredential(const GeometryHandle handle,
                                             const ::hgl::render::vulkan::GpuSubmissionToken &credential,
                                             const char *reason);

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

        /**
         * @brief 带完成证明源的分步泵（S3）。
         *
         * 每条带凭据的记录在推进前先问一次 oracle：只有判定 `Complete` 才把
         * `credential_proven` 置位，且**置位后单调不回退**（完成证明不可撤销）。
         * oracle 为空 / token 无效 / 判定非 Complete ⇒ 记录原样挂住。
         *
         * @param oracle 完成证明源，非拥有；调用期间必须有效（渲染层用栈上短生命周期对象）
         */
        int PumpGeometryRetirement(int max_records, const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);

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

        /// 因借用仍在手而停步的次数（可恢复：归还后泵接回载荷即继续）
        int GetRetireBlockBorrow()  const{return (int)retire_block_borrow;}

        /// 单帧记录预算被用满的次数（>0 表示泵在分摊，不是卡住）
        int GetRetireBudgetHits()   const{return (int)retire_budget_hits;}

        // ── 单资产卸载门禁（R4-e 引入；R5-d2 曾改为「时钟驱动」；S1 恢复 fail-closed）────
        //
        // 口径（S1）：解除条件**不再是**「退休时钟已绑定图形队列」。绑定一个队列只证明
        // 「有数可取」，不证明「GPU 已静默」：
        // - `submit + kGeometryRetireEpochDelay` 覆盖不了归零时**已录制未提交**的命令，
        //   也不覆盖归零之后由其它路径发出的提交；
        // - `GetSubmitCount()` / `GetProvenCompletedSerial()` 以 `instance_id` 分域
        //   （`VKQueue.cpp`），每个 `Queue` wrapper 一套序号；`VKRenderTargetData`
        //   每帧槽各有独立 wrapper，帧槽轮转 / RT 重建 / 多世界会让阈值与水印不同域；
        // - 一旦采信有限阈值，泵会**真的清零基行**并把行号放回可分配集（不只是 ID 复用，
        //   还包括在用最数据被改写）。
        // 因此在 S3 交出「不可变提交 token + 完成证明租约」之前，本门禁保持关闭：
        // 单资产 unload/replace 一律拒绝并计入 `refuse_single_unload`，几何体随
        // DeviceOwner 关闭序列在证明静默的点上排空（O1 = leak_and_report）。
        //
        // 「已经创建过有限记录怎么办」：有限 `ready_epoch` 只有一个产地 ——
        // `BeginRetire` 在门禁开启且时钟已绑定时登记。门禁不再自动开启 ⇒ 进程内不存在
        // 既有的有限记录与有限 deferred 项需要迁移；池里 owner=本闸门的 pending 项
        // 只可能来自 `UINT64_MAX` 的 pin，回收口仍是关闭静默点（`Clear` 内的
        // `CollectRetiredRowPools(UINT64_MAX)`）。其它 owner 域（世界标识 / 上下文）
        // 由各自的收集路径负责，本类无权也不得代为推进。
        //
        // 覆盖面：本类是单资产退休的唯一咽喉。`GeometryAsset::OnUnloadPayload`（负载卸载）
        // 是 `BeginRetire` 的唯一生产调用者，而引用归零策略是 `KeepMetaUnloadPayload`
        // （`GeometryAsset.cpp:18`）⇒ 「引用归零」与「显式卸载/替换」两条入口都收敛到这里。
        //
        // 关闭路径不需要豁免：`Clear()` / `~GeometryAssetRegistry()` 直接 delete 句柄，
        // 不经 `BeginRetire`；句柄析构另有 `IsGPURetireOpen()` 兜底（R4-pre-a）。

        /// 门禁是否仍拒绝单资产卸载（默认 true = 拒绝，证据不足时的安全侧）
        bool IsGeometryUnloadGateClosed()const{return !geometry_unload_gate_open.load();}

        /// 被门禁拒绝的单资产卸载次数（关闭报告 / 契约用）
        int GetRefusedSingleUnloadCount()const{return (int)refuse_single_unload.load();}

        /**
         * @brief 本轮泵是否有权采信「有限 `ready_epoch` + 运行期水印」这组证据。
         *
         * 恒等于 `门禁已解除 && 时钟已绑定`。生产路径没有任何代码解除门禁 ⇒ 运行期恒 false，
         * 泵只用关闭期成对静默证据推进，且**不会去读**那个可能随 RT 重建而失效的裸队列指针。
         * 这是 S1 的可观测不变量：它一旦在生产环境为 true，说明有人接回了未证明的卸载路径。
         */
        bool IsBoundedRetireEvidenceActive()const
        {
            return geometry_unload_gate_open.load() && nullptr != retire_clock_queue;
        }

        /**
         * @brief 解除单资产卸载门禁。S1 起**没有任何生产调用者**。
         *
         * 仅保留给：白盒测试（验证开闸后的移交/泵语义），以及 owner 在 S3 凭据落地后
         * 显式接回的接线点。运行期自动解除（旧 R5-d2 的 `PumpRetirementAfterSubmit`）
         * 已移除 —— 绑定队列不等于取得 GPU 静默证明。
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
     * 示例里创建器往往只是某个函数内的临时对象（`GeometryCreater pc(pool);`），
     * 而注册器是设备级的，不能长期持有它。用本作用域包住「建几何」的那几行即可：
     *
     * ```cpp
     * GeometryCreater pc(pool);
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
}//namespace hgl::scene
