#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/core/AssetAdmissionGate.h>
#include <hgl/scene/module/GraphModule.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/scene/ssbo/InstanceCustomData.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/ssbo/MaterialSSBOLayout.h>
#include <hgl/mtl/ShaderBufferSources.h>
#include <hgl/scene/ubo/GlobalAddresses.h>
#include <hgl/scene/assets/MaterialDataBlock.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceTelemetryLedger.h>
#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>
#include <hgl/render/vulkan/buffer/ActiveRowPool.h>
#include <hgl/render/vulkan/buffer/ArenaRangePool.h>
#include <hgl/render/vulkan/buffer/ActiveRowLease.h>
#include <hgl/render/vulkan/buffer/StructView.h>

#include <hgl/graph/CameraInfo.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl
{
    class ResourceDependencyGraph;
}//namespace hgl

namespace hgl::scene
{


class GlobalSSBOBufferRegistry;
class GlobalSSBORowRangeLease;

/**
 * 内容行（材质数据块等）有界退休的排期余量（rh7-material-data-retire）。
 *
 * 口径与 `GeometryRetirement.h` / `MaterialTextureReferencePool.h` 的同名常量一致：
 * 阈值取「退休时的成功提交序号 + 余量」，回收只在**已证明完成水位**越过该阈值时才放行。
 * 余量 > 0 是给「提交后隔帧才被引用」的窗口留保险，不是靠帧数猜测静默。
 */
constexpr uint64_t MaterialDataRowRetireEpochDelay = 3ull;

/**
 * 把成功提交序号换算成内容行的有界退休阈值。
 *
 * `submit_serial == 0` ⇒ `UINT64_MAX`：没有凭据时**不得**排出一个有限阈值，
 * 否则行会在仍可能被 GPU 引用时回收。此时退化成永久 pin（关闭期才收），fail-closed。
 */
inline uint64_t MaterialDataRowRetireEpoch(const uint64_t submit_serial)
{
    return (submit_serial > 0ull) ? (submit_serial + MaterialDataRowRetireEpochDelay) : UINT64_MAX;
}

/**
 * 逐实例自定义数据行的有界退休余量（rh7-custom-retire）。
 *
 * 刻意**复用**上面的材质行余量，不另立常量：两池同属 `GlobalSSBOBufferRegistry` 的内容行域，
 * 走同一个回收泵、同一份提交凭据口径。分开取值只会让「为什么这里 3、那里 4」变成无从追溯的
 * 魔法数；要调就一起调。
 */
constexpr uint64_t CustomDataRowRetireEpochDelay = MaterialDataRowRetireEpochDelay;

/**
 * 把成功提交序号换算成自定义数据行的有界退休阈值（rh7-custom-retire）。
 *
 * 语义与 `MaterialDataRowRetireEpoch` 逐字相同：`submit_serial == 0` ⇒ `UINT64_MAX`
 * （没有凭据就不排有限阈值，退化成永久 pin，fail-closed）。
 */
inline uint64_t CustomDataRowRetireEpoch(const uint64_t submit_serial)
{
    return (submit_serial > 0ull) ? (submit_serial + CustomDataRowRetireEpochDelay) : UINT64_MAX;
}

/**
 * `GlobalSSBOBufferRegistry::BindModelTemplateGeometry` 的结果（rh7-geometry-retire）。
 *
 * 四态而非 bool：调用方（模板构建）必须能区分「图没绑，顺序不变式仍只是默契」与
 * 「图在场但这条边登记被否决」—— 后者意味着模板会在无保护的情况下长期引用几何行，
 * 必须回滚模板；前者必须保持旧行为，不得把早期启动阶段/未接入图的路径变成错误。
 */
enum class ModelTemplateGeometryBind : uint8_t
{
    Bound,        ///< 边已登记（同三元组已存在时复用，同样算成功）
    Unavailable,  ///< 未绑定依赖图 ⇒ 不登记，行为与接入前逐字一致
    NoIdentity,   ///< 几何无注册表身份（同步手工来源）⇒ 不经资产表退休，无需边
    Rejected,     ///< 图在场但登记被否决（端点已死 / 策略不符 / 容量不足）⇒ 调用方须回滚
};

/**
 * GlobalSSBODataAccessor —— 全局 SSBO 行的 RAII 访问器。
 *
 * = 通用行租约 ActiveRowLease（关联池 + 申请行号 + 析构自动归还）
 *   + 全局类型与 SSBO 标识（::hgl::scene::GlobalSSBOType / ssbo_id）。
 *
 * 既支持材质字段（PBRSurface / EmissiveSurface / TransmissionSurface），
 * 也支持几何绘制参数（MeshDrawParams）。
 */
class GlobalSSBODataAccessor : public ::hgl::render::vulkan::ActiveRowLease
{
    ::hgl::scene::GlobalSSBOType global_ssbo_type = ::hgl::scene::GlobalSSBOType::MeshDrawParams;
    uint32_t ssbo_id = 0;

    GlobalSSBODataAccessor(
        ::hgl::render::vulkan::ActiveRowPool *pool,
        const ::hgl::scene::GlobalSSBOType in_type,
        const uint32_t in_ssbo_id)
        : ::hgl::render::vulkan::ActiveRowLease(pool)
        , global_ssbo_type(in_type)
        , ssbo_id(in_ssbo_id)
    {
    }

    friend class GlobalSSBOBufferRegistry;

public:
    GlobalSSBODataAccessor() = default;
    GlobalSSBODataAccessor(GlobalSSBODataAccessor &&) noexcept = default;
    GlobalSSBODataAccessor &operator=(GlobalSSBODataAccessor &&) noexcept = default;

    uint32_t GetDataID() const { return GetRowID(); }
    uint32_t GetSSBOId() const { return ssbo_id; }
    ::hgl::scene::GlobalSSBOType GetGlobalSSBOType() const { return global_ssbo_type; }

    GlobalSSBOBinding GetGlobalSSBOBinding() const
    {
        return {global_ssbo_type, ssbo_id, GetRowID()};
    }
};

struct GlobalRowBufferInfo
{
    ::hgl::scene::GlobalSSBOType global_ssbo_type = ::hgl::scene::GlobalSSBOType::PBRSurface;
    void *cpu_base = nullptr;
    uint64_t gpu_base = 0;
    uint32_t row_bytes = 0;
    uint32_t row_capacity = 0;
    ::hgl::render::vulkan::Buffer *buffer = nullptr;
};

/**
 * GlobalSSBOBufferRegistry —— 全局单一数组 SSBO 行池统一注册管理器。
 *
 * 统一管理通过全局固定上限 Arena 缓冲（持久 BDA 寻址）托管的数据池：
 * 1. 几何绘制参数（MeshDrawParams，112B）；
 * 2. 材质表面字段（PBRSurface 32B / EmissiveSurface 16B / TransmissionSurface 16B）。
 *
 * 特性：
 * - 启动时表驱动一次性分配所有 Arena Buffer，终身不重建，BDA 终身恒定；
 * - 自身闭环管理全局地址表（GlobalAddresses，SSBO + 设备地址；经 pc_root.addr_global_addresses
 *   下发，无绑定无集），启动时一次性写入，0 运行时 CPU 开销；
 * - 提供类型擦除与泛型并存的统一 RAII 租约访问器 GlobalSSBODataAccessor。
 *
 * ── 退休闸门（R4-pre-b）──────────────────────────────────────────────────────
 * 本注册表是**设备级共享**行池（各世界、各线程的几何/材质数据块都往这里取行），
 * 因此不能用某个世界的 `IsGPUQuiescent()`（它只看该世界 render_target 所在队列）来
 * 证明「没有帧仍在读这些行」。做法：
 *
 * 1. `retire_gate` 随注册表创建，`CreatePool` 把它挂到每个 `ActiveRowPool` 上；
 * 2. `GraphicsContext::Close()` 在 StopAdmissions 段 `CloseAdmissions(false)`，
 *    在 RetireResources 段（设备级静默已证明）`SetGPURetireOpen(true)`；
 * 3. 闸门关闭期间，所有归还点（`ReleaseID` / `ReleaseRowRange` / `GlobalSSBORowRangeLease`
 *    / `GlobalSSBODataAccessor` / `~Geometry` / 各回滚分支）自动变成 **pin**：行保持
 *    Active、转入延迟回收队列，绝不把可能仍被 GPU 引用的行号交给下一个申请者；
 * 4. 开闸后由 `CollectRetiredRowPools(UINT64_MAX)` 在**同一个证明静默的点**统一回收。
 *
 * 默认两位都是「开」⇒ 正常帧零行为变化；闸位只在主线程（Close 同线程约束）翻转。
 *
 * ── 基行（row base）可见性证明链（为什么「清零后复用」是安全的）────────────────
 * 1. `DeviceBufferFactory::CreateArenaBuffer` 用 `STORAGE | SHADER_DEVICE_ADDRESS
 *    | TRANSFER_SRC` 建缓冲，优先 ReBAR（HOST_VISIBLE|COHERENT 直写）否则落回宿主可见
 *    暂存；两种形态都由 `ActiveRowPool::Create` 建立**持久映射**；
 * 2. `Create` 里 `Map → memset(0) → MarkDirty`，行 0 作为永久零行常驻；`IsReady()`
 *    要求 `buffer && cpu_base && gpu_base && row_bytes && row_capacity` 全部成立，
 *    故 `RowCPU(id)` / `RowGPU(id)` 与 CPU 写入对 GPU 可见是创建期就断言过的事实；
 * 3. 每帧只有一次 `vkQueueSubmit`（见 R3-F/R3-H 的提交口径），所以「提交计数」与
 *    「GPU 完成」之间的因果关系是单一的，不存在多队列交叉导致的假静默；
 * 4. pin 模式永不返回行号，故「清零」只可能发生在已证明 GPU 不再引用该行的时刻。
 */
GRAPH_MODULE_CLASS(GlobalSSBOBufferRegistry)
{
private:
    /// 退休闸门（必须先于 pools 声明：池持有它的裸指针）。见类注释「退休闸门」。
    ::hgl::AssetAdmissionGate retire_gate;

    static bool IsArenaRangePoolType(const ::hgl::scene::GlobalSSBOType type)
    {
        switch (type)
        {
            case ::hgl::scene::GlobalSSBOType::MeshletVertexPool:
            case ::hgl::scene::GlobalSSBOType::MeshletTrianglePool:
            case ::hgl::scene::GlobalSSBOType::ClusterMetaPool:
            case ::hgl::scene::GlobalSSBOType::ClusterDescriptorPool:
            case ::hgl::scene::GlobalSSBOType::ClusterBoundsPool:
            case ::hgl::scene::GlobalSSBOType::ClusterGroupPool:
            case ::hgl::scene::GlobalSSBOType::ClusterMemberPool:
            case ::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool:
            // sc-lease：Spline 双池为「整块分配、整块确证退休」的连续区间语义。
            case ::hgl::scene::GlobalSSBOType::SplineCurvePool:
            case ::hgl::scene::GlobalSSBOType::SplineSectionPool:
                return true;
            default:
                return false;
        }
    }

    ::hgl::render::vulkan::ActiveRowPool pools[::hgl::scene::GlobalSSBOTypeCount];
    ::hgl::render::vulkan::ArenaRangePool range_pools[::hgl::scene::GlobalSSBOTypeCount];
    ::hgl::render::vulkan::Buffer *global_addresses_table_buffer = nullptr;
    ::hgl::render::vulkan::StructView<GlobalAddresses> *global_addresses_table = nullptr;
    uint64_t      global_addresses_addr = 0;      ///< 表**第 0 槽**基址；第 n 槽 = 基址 + n*槽步长
    bool initialized = false;
    bool gpu_detached = false;                    ///< 关闭期已撤掉地址表视图，禁止重建或晚写

    /// 注册表**实例代**（R4）：构造时取全局单调递增值，`Release()` 时再推进一代。
    /// 几何体在 `RegisterMeshDrawParams()` 时把它抄进 `Geometry::owner_generation`，
    /// 退休泵与析构据此判断「手上这些行号还属于当前这个注册表吗」——
    /// 注册表是设备级共享对象，而 `GraphicsContext` 以裸指针持有它，几何体完全可能活得比它久。
    uint64_t instance_generation = 0;

    /// P4 诊断快照注册 id（DebugBridge 关闭时恒为 0）。设备级全局资源 ⇒ owner_world=0。
    /// Release 时**先注销再释放缓冲**，避免能力表/快照持有悬空 buffer 指针；注册/注销
    /// 均在渲染线程（见 DebugCaptureQueue 生命周期契约）。
    uint64_t pool_capture_ids[::hgl::scene::GlobalSSBOTypeCount]{};
    uint64_t global_addresses_capture_id = 0;

    /// CPU 侧镜像：全局字段（所有帧槽相同）+ 每帧槽字段（sky / viewport / shadow 地址）。
    /// 写表时按槽组合 —— 表本体只有一份，槽靠「基址 + 槽号*槽步长」切分。
    GlobalAddresses global_addresses_global{};

    struct GlobalAddressesSlot
    {
        uint64_t viewport = 0;
    };
    GlobalAddressesSlot global_addresses_slots[kGlobalAddressesSlotCount];

    // ── 模型模板行号的代际身份（P2-3）────────────────────────────────────
    //
    // 模板行号由 `Acquire(ModelTemplatePool)` 发出、`ReleaseID` 归还，归还后可能被
    // 下一个模板复用（ABA）：旧实体持有旧行号 ⇒ **静默画成别人的模型**，不报错。
    // 因此在发号/归还处维护代际槽表，`ModelTemplateHandle` 成为跨帧身份，
    // 行号只是「当前解析结果」。
    //
    // 托管容器要求元素非平凡可拷贝（`ManagedArray` 会逐个 `delete` 指针），
    // 因此显式声明析构函数：语义仍是纯数据，但生命周期由容器负责。
    struct ModelTemplateSlot
    {
        uint32_t template_id = 0;

        // 必须是**用户提供**的析构函数（不能 = default）：托管容器以
        // 「非平凡可拷贝」为前置条件，default 析构仍是平凡的。
        ~ModelTemplateSlot() {}
    };

    GenerationalSlotMap<ModelTemplateTag, ModelTemplateSlot> model_template_slots;

    /// c44b：已发布（绑定表已登记）的模板行号。发布后的行只允许走退休入口，
    /// `ReleaseID` 的「构建失败回滚」语义不再适用。
    ValueArray<uint8_t>  model_template_published_;

    /// c44b：已受理退休、准入关闭（但身份可能仍有效，处于部分提交/待续状态）的行号。
    ValueArray<uint32_t> model_template_closing_;

    /// c44b：无法一次提交完的模板退休（部分部件行已进延迟回收，不可回滚）。
    /// 责任由注册表承接，`PumpPendingModelTemplateRetires()` 从 `next_part` 续做。
    struct PendingModelTemplateRetire
    {
        uint32_t    template_id = ssbo::kInvalidModelTemplateID;
        uint64_t    ready_epoch = UINT64_MAX;
        const void *owner       = nullptr;
        uint32_t    first_part  = 0;
        uint32_t    part_count  = 0;
        uint32_t    next_part   = 0;
    };

    ValueArray<PendingModelTemplateRetire> pending_model_template_retires_;

    /**
     * 模型模板份额注册表（非拥有，c44-model-template）。
     *
     * 只在「能不能退休」这一个判断上使用：`RetireModelTemplateDeferred` 先问份额。
     * 不参与发号、不参与行回收、也不是完成证据。
     */
    ResourceHolderRegistry<ModelTemplateTag> *model_template_holders_ = nullptr;

    /// 载荷存储：托管容器持有并发出对象，地址稳定（`Create`/`Remove` 即唯一的
    /// 分配与释放点，本文件不再出现裸 `new`/`delete`）。
    ManagedArray<ModelTemplateSlot>                         model_template_slot_store;

    /// 依赖图（rh7-geometry-retire）：与 `GeometryAssetRegistry` / `PrimitiveAssetRegistry`
    /// 是**同一张图**（`GraphicsContext::resource_dependency_graph_`），由上下文在创建本
    /// 注册表后绑定。模板行把 `geometry_id` 烘进 VRAM，而构建过程不持有几何的强引用，
    /// 因此「模板先注销、几何后退休」原先只是调用顺序上的默契（见 ModelTemplateManager.h
    /// R5-c3）；绑定后它变成图事实：模板在世期间几何退休普查恒 `BlockedByDependents`。
    /// 为 nullptr ⇒ 完全不触碰依赖图，行为与接入前逐字一致。
    ResourceDependencyGraph *dependency_graph = nullptr;

    /// 图寿命证明：登记/摘除模板→几何边之前必须能证明图仍在世。
    ResourceUnloadAdmission   graph_admission;

    /// 调用方**要求**过接入（无论成功与否）：区分「从未接入」与「接入失败」。
    bool                      admission_required = false;

    /// 摘掉某个模板身份登记的全部出边（定义在 .cpp：需要依赖图的完整类型）。
    void RemoveModelTemplateGeometryEdges(const ModelTemplateHandle &handle);

    /// 摘净全部在世模板身份的出边（拆池/析构前的关闭普查兜底）。
    void RemoveAllModelTemplateGeometryEdges();

    GlobalSSBOBufferRegistry(GraphicsContext *);
    ~GlobalSSBOBufferRegistry();

    friend class GraphModuleManager;
    friend class GraphicsContext;

    void OnGraphicsContextChanged(GraphicsContext *) override;
    bool InitializePools();
    bool CreatePool(const GlobalSSBOConfig &config);
    bool InitializeGlobalAddressesTable();

    /// 注销捕获并解挂地址表视图，返回有效句柄快照；不在此请求载荷退休或拆行池。
    BufferHandle DetachGlobalAddressesTable();
    void DetachGlobalAddressesTableForClose();

    /// 模板行身份失效（P2-3）单点：让该行号对应的句柄立即失效，再销毁载荷。
    /// `ReleaseID` 与延迟退休（`RetireModelTemplateDeferred`）共用此入口，
    /// 保证「身份失效」与「行退休」同源 —— 先失效、后销毁，避免「句柄有效、对象已没了」。
    void InvalidateModelTemplateIdentity(uint32_t template_id)
    {
        const ModelTemplateHandle handle = model_template_slots.FindIf(
            [template_id](const ModelTemplateSlot &slot) { return slot.template_id == template_id; });

        if (!handle.IsValid())
            return;

        // rh7-geometry-retire（R5-c3 图强制）：模板身份失效的**唯一**收口处顺手摘掉
        // 本模板登记的全部出边（`template.geometry`）。摘边必须排在 `Release` 之前 ——
        // 依赖图按 dependent 身份定位边，且「模板不再存活」与「不再 pin 住几何」必须
        // 是同一个瞬间的事实，否则几何会在身份已死之后仍被一条幽灵边长期 pin 住。
        // 未绑定依赖图时该调用是空操作，行为与接入前逐字一致。
        RemoveModelTemplateGeometryEdges(handle);

        // c44b：身份失效即「未发布、不再关闭」——行号将来被复用时必须从干净状态开始。
        MarkModelTemplateUnpublished(template_id);
        ClearModelTemplateClosing(template_id);

        if (ModelTemplateSlot *slot = model_template_slots.Release(handle))
            model_template_slot_store.Remove(slot);

        // Settle the last share return only after authority proves the identity dead.
        if (model_template_holders_)
            model_template_holders_->Forget(handle);

        GetResourceTelemetryLedger().Publish(this, model_template_slots,
                                             sizeof(ModelTemplateSlot) + sizeof(uint32));
    }

public:
    void Release() override;

    /// 离屏测试支点：无 VkDevice 时仅建模型模板/部件两池的 CPU 宿主行空间。
    /// 行生命周期 / 身份 / 延迟退休 / 收割与真机完全同源；不建全局地址表、不接诊断快照。
    /// 仅供测试构造真实注册表使用（经 `GraphModuleManager::GetOrCreate`，gc=nullptr）。
    /// `part_reserve_rows` 默认取生产配置（1）；测试可上调以验证预留行的退休原子性。
    bool InitializeHostBackedForTest(uint32_t part_reserve_rows = 1);

    bool IsInitialized() const { return initialized; }

    /// 当前注册表实例代。与 `Geometry::GetOwnerGeneration()` 不等 ⇒ 期间发生过 Release()/重建，
    /// 持有旧代的退休记录必须**停止归还**并报错（见 R4 的 pin 口径）。
    uint64_t GetInstanceGeneration() const { return instance_generation; }

    /// 取一个进程内单调递增的代值（构造与 Release 共用，永不为 0）。
    static uint64_t NextInstanceGeneration();

    // ---- 退休闸门（R4-pre-b；与其余注册表/资产树同名转发，Close 流程口径统一）----

    /// 是否仍接受新的行申请（准入位）。
    bool AreAdmissionsOpen() const { return retire_gate.AreAdmissionsOpen(); }

    /// 是否允许真正把行号还给可分配空间（GPU 退休位）。
    bool IsGPURetireOpen() const { return retire_gate.IsGPURetireOpen(); }

    /// 关准入（幂等）；`gpu_retire_open` = 关闭流程此刻是否已具备安全退休的证据。
    void CloseAdmissions(bool gpu_retire_open) { retire_gate.CloseAdmissions(gpu_retire_open); }

    /// 只翻退休位（不反向打开准入）。开闸后必须紧跟一次 CollectRetiredRowPools。
    void SetGPURetireOpen(bool open) { retire_gate.SetGPURetireOpen(open); }

    /// 被拒绝的准入次数（写进关闭报告）。
    uint32_t GetRefusedAdmissionCount() const { return retire_gate.GetRefusedAdmissionCount(); }

    /// 被记账的退休次数（pin 与拒绝都计这里）。
    uint32_t GetRefusedRetirementCount() const { return retire_gate.GetRefusedRetirementCount(); }

    /// 记一次「绕过/未能走通退休」的账（计数进闸门，告警只发一次）。
    /// 各归还点自行 pin 时用它将同一事实计入报告，口径与 `ActiveRowPool` 的闸门 pin 一致。
    void NoteRetireRefusal(const char *what) { retire_gate.NoteRetireRefusal(what); }

    /// 当前处于 pin（已受理归还、待回收）状态的行数，跨全部行池。
    uint32_t GetPinnedRowCount() const;

    /**
     * 回收 pin 队列中到期的行。
     *
     * **两条证据路径**（R5-c）：
     * - `completed_epoch == UINT64_MAX`：只有关闭期（退休已开闸 = 已证明静默）才允许，
     *   此时可以收 `ready_epoch = UINT64_MAX` 的 pin 行。
     * - `completed_epoch` 有限：运行期有界回收，**不需要**退休已开闸。有限水印永远
     *   `< UINT64_MAX`，因此 pin 行在 `CollectRecyclable` 的 `ready_epoch > completed_epoch`
     *   比较里天然落选 —— 「没证明静默就绝不回收 pin」由数据本身保证，不靠调用方自觉。
     *
     * @param completed_epoch 主图形队列「已证明完成」水位线（`GetProvenCompletedSerial`），
     *        或在已证明设备静默的调用点传 UINT64_MAX（口径见 ReleaseDeferred 的 R3-G 契约）。
     * @param max_rows 单次回收上限（成本护栏）。默认不限 = 关闭期排空。
     *
     * owner 域 = 本闸门的 pin 域；其它 owner（如世界级的 ModelTemplate 回收）不受影响。
     */
    uint32_t CollectRetiredRowPools(uint64_t completed_epoch, uint32_t max_rows = UINT32_MAX);

    ::hgl::render::vulkan::ActiveRowPool *GetPool(::hgl::scene::GlobalSSBOType type)
    {
        if (!IsGlobalSSBOType(type) || IsArenaRangePoolType(type))
            return nullptr;
        return &pools[static_cast<uint32_t>(type)];
    }

    const ::hgl::render::vulkan::ActiveRowPool *GetPool(::hgl::scene::GlobalSSBOType type) const
    {
        if (!IsGlobalSSBOType(type) || IsArenaRangePoolType(type))
            return nullptr;
        return &pools[static_cast<uint32_t>(type)];
    }

    ::hgl::render::vulkan::ArenaRangePool *GetRangePool(::hgl::scene::GlobalSSBOType type)
    {
        if (!IsGlobalSSBOType(type) || !IsArenaRangePoolType(type))
            return nullptr;
        return &range_pools[static_cast<uint32_t>(type)];
    }

    const ::hgl::render::vulkan::ArenaRangePool *GetRangePool(::hgl::scene::GlobalSSBOType type) const
    {
        if (!IsGlobalSSBOType(type) || !IsArenaRangePoolType(type))
            return nullptr;
        return &range_pools[static_cast<uint32_t>(type)];
    }

    uint64_t GetGPUBase(::hgl::scene::GlobalSSBOType type) const
    {
        if (const auto *range_pool = GetRangePool(type))
            return range_pool->GetGPUBase();
        const auto *pool = GetPool(type);
        return pool ? pool->GetGPUBase() : 0;
    }

    uint32_t GetSSBOId(::hgl::scene::GlobalSSBOType type) const
    {
        if (const auto *range_pool = GetRangePool(type))
            return range_pool->GetSSBOId();
        const auto *pool = GetPool(type);
        return pool ? pool->GetSSBOId() : 0;
    }

    uint32_t GetRowBytes(::hgl::scene::GlobalSSBOType type) const
    {
        if (const auto *range_pool = GetRangePool(type))
            return range_pool->GetRowBytes();
        const auto *pool = GetPool(type);
        return pool ? pool->GetRowBytes() : 0;
    }

    /// 本帧槽的表地址（pc_root.addr_global_addresses 的取址来源；未初始化时为 0）。
    /// 槽号取模 —— 调用方直接送 Context::Runner().GetFrameIndex() 或 CameraRow % 槽总数。
    uint64_t GetGlobalAddressesAddress() const;

    /// 按「全局字段 + 该槽的 viewport 地址」组合并写入某帧槽（无变化则跳过）。
    /// 注：sky / shadow 已按 C2 随世界（写 `WorldAddresses`）⇒ 不再是本表的字段。
    bool CommitSlot();
    bool CommitAllSlots();

    /// viewport 是单份 buffer（内容按 pass/RT 覆盖写、地址恒定）⇒ 一个地址写满所有帧槽。
    void SetViewportAddress(uint64_t addr);

    /// 调色板地址（BDA）：内容长期有效，地址只在 buffer 重建时才变（当前实现不重建）。
    void UpdateColorPaletteAddress(uint64_t addr_color_palette);

    uint32_t Acquire(::hgl::scene::GlobalSSBOType type)
    {
        auto *pool = GetPool(type);
        if (!pool)
            return ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;

        const uint32_t id = pool->Acquire();
        if (id == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            return id;

        // 模板行：登记代际身份（P2-3）。同一行号被复用时旧句柄必然失效。
        if (type == ::hgl::scene::GlobalSSBOType::ModelTemplatePool)
        {
            auto *slot = model_template_slot_store.Create();
            if (!slot)
            {
                pool->Release(id);   // 绝不发出无人认领的行号
                return ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
            }
            slot->template_id = id;

            // 两阶段登记（rh2-registry-commit）：身份预留 + 提交全部成功后才算登记。
            // 失败时连行号一起退回，绝不发出无人认领的行号，也不留下没有身份的模板行。
            ResourceRegistryTransaction<ModelTemplateTag, ModelTemplateSlot> tx;

            if (tx.PrepareUnnamed(model_template_slots, slot) != RegistryPrepareResult::Ok
                || !tx.Commit().IsValid())
            {
                MLogErrorF(ECSCore,"[GlobalSSBOBufferRegistry] 模板行身份登记失败，行号已退回");
                model_template_slot_store.Remove(slot);
                pool->Release(id);
                return ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
            }

            // 遥测（P4-4）：把模板行的健康度推给全局账本。
            GetResourceTelemetryLedger().Publish(this, model_template_slots,
                                                 sizeof(ModelTemplateSlot) + sizeof(uint32));
        }

        return id;
    }

    /// 归还单行。退休未开闸时由池转为 pin（行保持占用、计入退休拒绝），
    /// 返回 true 只表示「归还已受理」。
    /// `ready_epoch` 有限 ⇒ 有界退休（见 `ActiveRowPool::Release`），与闸门开启状态无关。
    bool ReleaseID(::hgl::scene::GlobalSSBOType type, uint32_t id, uint64_t ready_epoch = UINT64_MAX)
    {
        auto *pool = GetPool(type);
        if (!pool)
            return false;

        // 已发布的模板行不得绕过消费者份额（fix-model-template-retire）。
        // `ReleaseID` 在本域只承担「构建失败回滚」：那条路径上模板从未对外发布，
        // 因此没有任何绑定/份额。一旦有份额，说明它在被消费者使用，只允许走
        // `RetireModelTemplate*` 的份额判据，绝不静默销毁。
        //
        // c44b：发布态是**独立**判据 —— 「此刻恰好没有份额」不等于「从未发布」，
        // 绑定表仍可能在引用这一行。
        if (type == ::hgl::scene::GlobalSSBOType::ModelTemplatePool
         && IsModelTemplatePublished(id))
        {
            MLogErrorF(ECSCore,"[GlobalSSBOBufferRegistry] ReleaseID 被拒绝：模板行 {} 已发布（已发布模板必须走退休入口）", id);
            return false;
        }

        if (type == ::hgl::scene::GlobalSSBOType::ModelTemplatePool
         && ModelTemplateHasShares(GetModelTemplateHandle(id)))
        {
            MLogErrorF(ECSCore,"[GlobalSSBOBufferRegistry] ReleaseID 被拒绝：模板行 {} 仍有消费者份额（已发布模板必须走退休入口）", id);
            return false;
        }

        const bool accepted = pool->Release(id, ready_epoch);
        if (!accepted)
            return false;   // 被 pin / 拒绝：行仍归本模板，句柄必须继续有效

        // 模板行：让该行号对应的句柄立即失效（P2-3）。先失效、后销毁载荷 ——
        // 反过来的话，释放与消费方一次 Resolve 之间会出现「句柄有效、对象已没了」。
        if (type == ::hgl::scene::GlobalSSBOType::ModelTemplatePool)
            InvalidateModelTemplateIdentity(id);

        return true;
    }

    /// 延迟退休模板行：有界退休 + 身份失效**同源**（P2-3 / 模型模板退休 P0）。
    ///
    /// 与 `ReleaseID` 的区别：`ReleaseID` 走 `pool->Release`，有限 epoch 时 owner 取
    /// 本池退休闸门；本方法保留**显式 owner**（世界级 ModelTemplate 回收域），由
    /// `ModelTemplateManager::RetireModelTemplate` 传入，收割时按同一 owner 匹配。
    /// 受理成功即让旧句柄失效；行号要等 `CollectRecyclable(completed_epoch, …, owner)`
    /// 追平水印后才真正清零复用 —— 旧句柄在此期间恒不可解析，杜绝行号 ABA。
    bool RetireModelTemplateDeferred(uint32_t template_id, uint64_t ready_epoch, const void *owner)
    {
        auto *pool = GetPool(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
        if (!pool)
            return false;

        // c44：还有消费者声明要长期持有它 ⇒ 不接受退休（身份保持有效，调用方稍后重试）。
        // 判据必须早于 `ReleaseDeferred` 与身份失效：一旦受理，行就进了延迟回收队列，
        // 再想「等消费者归还」就得把已经失效的身份复活 —— 那是做不到的。
        if (ModelTemplateHasShares(GetModelTemplateHandle(template_id)))
            return false;

        if (!pool->ReleaseDeferred(template_id, ready_epoch, owner))
            return false;

        InvalidateModelTemplateIdentity(template_id);
        return true;
    }

    /**
     * 注入模型模板份额注册表（非拥有，c44-model-template）。
     *
     * 为空 ⇒ 份额机制未接线，`ModelTemplateHasShares` 恒假，行为与接入前一致。
     */
    void SetModelTemplateHolders(ResourceHolderRegistry<ModelTemplateTag> *holders) noexcept
    {
        model_template_holders_ = holders;
    }

    ResourceHolderRegistry<ModelTemplateTag> *GetModelTemplateHolders() const noexcept
    {
        return model_template_holders_;
    }

    /// 该模板身份是否仍有在世份额（未注入注册表 ⇒ false，不声称有证据）。
    bool ModelTemplateHasShares(const ModelTemplateHandle handle) const noexcept
    {
        return model_template_holders_ && handle.IsValid()
            && model_template_holders_->HasAny(handle);
    }

    /**
     * 该模板身份当前的在世份额数（未注入注册表 / 无效身份 ⇒ 0）。
     *
     * 「自己那一份」与「别人那一份」的区分只能靠计数：份额机制不记录持有者。
     * 调用方（世界绑定表）在交出自身份额之前先问一次，> 1 就说明还有别的
     * 消费者 —— 此时**什么都不该动**，否则交出份额后绑定仍在却没有保护。
     */
    uint32 ModelTemplateShareCount(const ModelTemplateHandle handle) const noexcept
    {
        if (!model_template_holders_ || !handle.IsValid())
            return 0;

        return model_template_holders_->Count(handle);
    }

    /// ── c44b：发布态 / 关闭态 / 退休事务待续记录 ──────────────────────────

    /// 该模板行是否已发布（绑定表已登记）。已发布 ⇒ `ReleaseID` 不再是合法回滚入口。
    bool IsModelTemplatePublished(const uint32_t template_id) const
    {
        return template_id < static_cast<uint32>(model_template_published_.GetCount())
            && model_template_published_[template_id] != 0;
    }

    void MarkModelTemplatePublished(const uint32_t template_id)
    {
        while (static_cast<uint32>(model_template_published_.GetCount()) <= template_id)
            model_template_published_.Add(static_cast<uint8_t>(0));

        model_template_published_[template_id] = 1;
    }

    void MarkModelTemplateUnpublished(const uint32_t template_id)
    {
        if (template_id < static_cast<uint32>(model_template_published_.GetCount()))
            model_template_published_[template_id] = 0;
    }

    /// 该模板是否已受理退休（准入关闭）。关闭后不得再发行新份额。
    bool IsModelTemplateClosing(const uint32_t template_id) const
    {
        for (int i = 0; i < model_template_closing_.GetCount(); ++i)
            if (model_template_closing_[i] == template_id)
                return true;

        return false;
    }

    void MarkModelTemplateClosing(const uint32_t template_id)
    {
        if (!IsModelTemplateClosing(template_id))
            model_template_closing_.Add(template_id);
    }

    void ClearModelTemplateClosing(const uint32_t template_id)
    {
        for (int i = model_template_closing_.GetCount() - 1; i >= 0; --i)
            if (model_template_closing_[i] == template_id)
                model_template_closing_.Delete(i, 1);
    }

    /// 登记一笔待续退休事务；返回 false 表示登记失败（调用方必须保留自己的责任）。
    bool HandoffModelTemplateRetire(const uint32_t template_id, const uint64_t ready_epoch,
                                    const void *owner, const uint32_t first_part,
                                    const uint32_t part_count, const uint32_t next_part)
    {
        return pending_model_template_retires_.Add(
            PendingModelTemplateRetire{template_id, ready_epoch, owner,
                                       first_part, part_count, next_part}) >= 0;
    }

    /**
     * **R4-a**：在第一条不可逆提交之前预留待续退休事务。
     *
     * 返回记录索引（>=0）⇒ 责任已由注册表承接，调用方可以开始 `ReleaseDeferred`
     * 并用 `UpdatePendingModelTemplateRetire()` 原地推进 `next_part`（不再二次分配）。
     * 返回 -1 ⇒ 一个字节都不许改：模板行、部件行、绑定与份额都必须原样保留。
     */
    int ReservePendingModelTemplateRetire(const uint32_t template_id, const uint64_t ready_epoch,
                                          const void *owner, const uint32_t first_part,
                                          const uint32_t part_count)
    {
        return pending_model_template_retires_.Add(
            PendingModelTemplateRetire{template_id, ready_epoch, owner,
                                       first_part, part_count, 0u});
    }

    /// 原地推进已预留事务的提交进度（预留之后不再分配）。
    bool UpdatePendingModelTemplateRetire(const int index, const uint32_t next_part)
    {
        if (index < 0 || index >= pending_model_template_retires_.GetCount())
            return false;

        pending_model_template_retires_[index].next_part = next_part;
        return true;
    }

    /// 撤销一份**尚未提交任何行**的预留（已提交任何行之后只允许推进，不允许撤销）。
    void CancelPendingModelTemplateRetire(const int index)
    {
        if (index >= 0 && index < pending_model_template_retires_.GetCount())
            pending_model_template_retires_.Delete(index, 1);
    }

    uint32_t PendingModelTemplateRetireCount() const
    {
        return static_cast<uint32_t>(pending_model_template_retires_.GetCount());
    }

    /// 推进待续退休事务；返回本轮结清的模板数。
    uint32_t PumpPendingModelTemplateRetires()
    {
        uint32_t settled = 0;

        for (int i = pending_model_template_retires_.GetCount() - 1; i >= 0; --i)
        {
            PendingModelTemplateRetire rec = pending_model_template_retires_[i];

            auto *parts = GetPool(::hgl::scene::GlobalSSBOType::ModelPartPool);

            if (!parts)
                continue;                       // 池不在 ⇒ 责任保留，等可推进时再试

            // R4-b：还有消费者在世 ⇒ **连部件行都不能先回收**。其它世界此刻仍可能
            // 用这些部件行渲染；先摘行会让它们读到别人的 MeshDrawParams。
            {
                const ModelTemplateHandle live = GetModelTemplateHandle(rec.template_id);

                if (live.IsValid() && ModelTemplateHasShares(live))
                {
                    pending_model_template_retires_[i] = rec;   // 保留，等归还
                    continue;
                }
            }

            bool blocked = false;

            while (rec.next_part < rec.part_count)
            {
                const uint32_t row = rec.first_part + rec.next_part;

                // 上次已提交的部分仍是 pending ⇒ 跳过；只有「仍 Active 且未 pending」
                // 才需要提交（重复 ReleaseDeferred 会被拒，不能当成失败）。
                if (parts->IsActive(row) && !parts->IsPendingRelease(row))
                {
                    if (!parts->ReleaseDeferred(row, rec.ready_epoch, rec.owner))
                    {
                        blocked = true;
                        break;
                    }
                }

                ++rec.next_part;
            }

            if (blocked)
            {
                pending_model_template_retires_[i] = rec;
                continue;
            }

            // 模板行本身：身份仍可解析才需要退休；已失效即已结清（例如关闭路径）。
            const ModelTemplateHandle handle = GetModelTemplateHandle(rec.template_id);

            if (ResolveModelTemplateID(handle) != ssbo::kInvalidModelTemplateID)
            {
                if (!RetireModelTemplateDeferred(rec.template_id, rec.ready_epoch, rec.owner))
                {
                    // 仍被别的原因挡住（份额 / 行状态）⇒ 责任保留。
                    pending_model_template_retires_[i] = rec;
                    continue;
                }
            }

            pending_model_template_retires_.Delete(i, 1);
            ++settled;
        }

        return settled;
    }

    /**
     * 发行一份模板份额。
     *
     * 未注入注册表 / 身份不可解析 / 身份已进入退休 ⇒ 失败（fail-closed）。
     * 这里的「已进入退休」体现为句柄不可解析：`RetireModelTemplateDeferred` 是
     * 模板身份失效的唯一入口，它先判份额再失效身份，因此「能解析」等价于
     * 「尚未受理退休」。
     */
    bool AcquireModelTemplateShare(const ModelTemplateHandle handle,
                                  ResourceHolderShare<ModelTemplateTag> &out_share)
    {
        if (!model_template_holders_ || !handle.IsValid())
            return false;

        if (ResolveModelTemplateID(handle) == ssbo::kInvalidModelTemplateID)
            return false;

        // c44b：已受理退休（准入已关闭）⇒ 不得再发行 —— 部分提交中的模板
        // 若还能被新消费者取得，就会变成「有份额的活模板」，退休永远收敛不了。
        if (IsModelTemplateClosing(ResolveModelTemplateID(handle)))
            return false;
        // （本域不装最后归还钩子）。身份仍可解析 ⇒ 撤销占位后重新发行，否则解绑
        // 后重新绑定同一模板会永久失败。
        if (model_template_holders_->HasPendingReturn(handle))
        {
            if (ResolveModelTemplateID(handle) == ssbo::kInvalidModelTemplateID)
                return false;

            model_template_holders_->WithdrawPendingReturn(handle);
        }

        if (model_template_holders_->Acquire(handle, out_share) != HolderAcquireStatus::Ok)
            return false;

        // 发行与「受理退休」之间没有锁：拿到份额后必须再确认身份仍可解析，
        // 否则会让新消费者在已闭入的身份上开始使用。
        if (ResolveModelTemplateID(handle) == ssbo::kInvalidModelTemplateID)
        {
            out_share.Release();
            return false;
        }

        return true;
    }

    bool Write(::hgl::scene::GlobalSSBOType type, uint32_t id, const void *data, uint32_t bytes)
    {
        auto *pool = GetPool(type);
        if (!pool || !data || bytes == 0)
            return false;
        void *dst = pool->RowCPU(id);
        if (!dst || bytes > pool->GetRowBytes())
            return false;
        memcpy(dst, data, bytes);

        // 模板行代际戳（rh5-cull-history）：所有模板行写入都在此唯一收口盖写，
        // 调用方新构造 / 读改写都不需要（也不应该）自己维护该字段。身份已失效
        // （退休窗口内）或未登记时盖 0，消费侧的 epoch 锚定据此保守失效。
        if (type == ::hgl::scene::GlobalSSBOType::ModelTemplatePool
            && bytes == sizeof(ssbo::ModelTemplateRow))
        {
            static_cast<ssbo::ModelTemplateRow *>(dst)->template_generation =
                GetModelTemplateHandle(id).Generation();
        }

        return pool->CommitRow(id);
    }

    template<typename T>
    bool Write(::hgl::scene::GlobalSSBOType type, uint32_t id, const T &val)
    {
        return Write(type, id, &val, sizeof(T));
    }

    bool IsActive(::hgl::scene::GlobalSSBOType type, uint32_t id) const
    {
        const auto *pool = GetPool(type);
        return pool ? pool->IsActive(id) : false;
    }

    // ---- 模板 → 几何 依赖边（rh7-geometry-retire / R5-c3 图强制）----

    /// 绑定依赖图，口径与 `GeometryAssetRegistry::SetDependencyGraph` /
    /// `PrimitiveAssetRegistry::SetDependencyGraph` 一致：由 `GraphicsContext` 在创建
    /// 本注册表之后立刻绑定那张进程内唯一的图。**必须在构建任何模板之前绑定**，
    /// 已建成的模板不会被补登记（与图元表的约定同源）。传 nullptr = 解绑。
    ///
    /// @return false = 已要求绑定但没能取得图寿命信标：本注册表保持未绑定并记下
    ///         「准入已被要求」，模板边登记必须拒绝而不是解引用未经验证的地址。
    bool SetDependencyGraph(ResourceDependencyGraph *graph)
    {
        if (!graph)
        {
            dependency_graph   = nullptr;
            admission_required = false;
            return true;
        }

        admission_required = true;
        dependency_graph   = nullptr;

        if (!graph_admission.Bind(*graph))
            return false;

        dependency_graph = graph;
        return true;
    }

    /// 是否已取得可证明的依赖图寿命（未绑定或绑定失败均为 false）。
    bool HasDependencyAdmission() const { return dependency_graph && graph_admission.IsBound(); }

    /// 是否被要求接入依赖准入却没拿到证明。
    bool IsDependencyAdmissionRequired() const { return admission_required; }

    /// 当前绑定的依赖图（未绑定返回 nullptr）。
    ResourceDependencyGraph *GetDependencyGraph() const { return dependency_graph; }

    /// 登记「模板 → 几何」出边（reason = `"template.geometry"`，见 .cpp 的字面量）。
    ///
    /// 幂等键是 (dependent, dependency, reason) 三元组，同一模板重复绑定同一几何不会
    /// 产生第二条边；同一几何被多个模板共享则是多条边（每个模板各自 pin 一次）。
    /// 摘边不需要调用方负责：`InvalidateModelTemplateIdentity` 是模板身份失效的单点，
    /// 在那里按 dependent 身份整体摘出，覆盖 `ReleaseID` / `RetireModelTemplateDeferred`
    /// 两条归还路径与所有回滚分支。
    ModelTemplateGeometryBind BindModelTemplateGeometry(uint32_t template_id,
                                                        const hgl::GeometryHandle &geometry_handle);

    // ---- 模型模板行的代际身份（P2-3）----

    uint64 GetModelTemplateDomain() const { return model_template_slots.GetDomain(); }

    /// 行号 → 句柄；不是当前存活模板行（含 0 / 已归还）返回无效句柄。
    ModelTemplateHandle GetModelTemplateHandle(const uint32_t template_id) const
    {
        if (template_id == 0 || template_id == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            return ModelTemplateHandle();

        return model_template_slots.FindIf(
            [template_id](const ModelTemplateSlot &slot) { return slot.template_id == template_id; });
    }

    /**
     * 句柄 → 行号。**失效即 0**（kInvalidModelTemplateID）：行已被归还/复用、
     * 设备换代、或句柄不属于本注册表 —— 消费方必须据此跳过该模板，绝不能用旧行号。
     */
    uint32_t ResolveModelTemplateID(const ModelTemplateHandle handle) const
    {
        const ModelTemplateSlot *slot =
            const_cast<GenerationalSlotMap<ModelTemplateTag, ModelTemplateSlot> &>(model_template_slots)
                .PeekForDiagnostics(handle);

        return slot ? slot->template_id : 0u;
    }

    GenerationalSlotMap<ModelTemplateTag, ModelTemplateSlot>::Stats GetModelTemplateHandleStats() const
    {
        return model_template_slots.GetStats();
    }

    // ---- 连续行区间（批量数据块专用）----
    //
    // 单行接口（Acquire/Write）刻意保持不动；批量走下面这组：一次拿一整段**连续**
    // 行号，块内第 i 行 ⇒ 池行号 `first + i`（调用方不需要持有行号表）。

    /// 申请 count 行连续区间，返回首行号；失败返回 InvalidRowID（全有或全无）。
    uint32_t AcquireRowRange(::hgl::scene::GlobalSSBOType type, uint32_t count)
    {
        if (auto *range_pool = GetRangePool(type))
            return range_pool->AcquireRange(count);
        auto *pool = GetPool(type);
        return pool ? pool->AcquireRun(count) : ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
    }

    /// 归还连续区间。退休未开闸时逐行转为 pin（见 ActiveRowPool::ReleaseRun）。
    /// `ready_epoch` 有限 ⇒ 有界退休（同上），与闸门开启状态无关。
    bool ReleaseRowRange(::hgl::scene::GlobalSSBOType type, uint32_t first, uint32_t count,
                         uint64_t ready_epoch = UINT64_MAX)
    {
        if (auto *range_pool = GetRangePool(type))
            return range_pool->ReleaseRange(first, count, ready_epoch);
        auto *pool = GetPool(type);
        return pool ? pool->ReleaseRun(first, count, ready_epoch) : false;
    }

    /**
     * 有界归还连续区间（rh7-material-data-retire）：与 `GlobalSSBORowRangeLease::Release()`
     * 的永久 pin 分开。
     *
     * 有限阈值 ⇒ 整段进延迟回收队列，由 `CollectRetiredRowPools(已证明完成水位)` 放行；
     * 受理与退休闸门**是否开闸无关**（口径同 `RetireRowRangeByEvidence`）。
     *
     * fail-closed：`ready_epoch == 0` 或 `UINT64_MAX` 一律按永久 pin 处理 ——
     * 阈值 0 会被任何水位线立刻越过，等于「没证明静默就回收」。
     *
     * 与 `RetireRowRangeByEvidence` 的区别：后者取逐行触碰记账的最大值，任一行未记账
     * 就整段退回 pin；本入口由调用方直接给出提交序号换算的阈值，不依赖触碰记账接线。
     */
    bool RetireRowRangeBounded(::hgl::scene::GlobalSSBOType type, uint32_t first, uint32_t count, uint64_t ready_epoch)
    {
        const uint64_t epoch = (ready_epoch > 0ull && ready_epoch != UINT64_MAX)
                                 ? ready_epoch
                                 : UINT64_MAX;
        return ReleaseRowRange(type, first, count, epoch);
    }

    /**
     * 记账入口（R5-b）：登记「本段行在该提交序号仍可能被 GPU 引用」。
     *
     * `serial` 必须是主图形队列**已成功提交**计数
     * （`WorldRenderEnvironment::GetGraphicsSubmitSerial()`），禁止帧计数。
     * 返回实际记账行数；池缺失 / serial 未知 / 范围非法 ⇒ 0，调用方据此退回 pin。
     *
     * 写行与记账必须在同一线程（与 `Write`/`CommitRow` 同规格）。
     */
    uint32_t StampRowRangeTouch(::hgl::scene::GlobalSSBOType type, uint32_t first, uint32_t count, uint64_t serial)
    {
        if (auto *range_pool = GetRangePool(type))
            return range_pool->StampRangeTouch(first, count, serial);
        auto *pool = GetPool(type);
        return pool ? pool->StampRangeTouch(first, count, serial) : 0u;
    }

    /**
     * 按触碰记账退休连续区间（R7-buffer）：阈值取区间内最大触碰序号，
     * 任一行无记账 ⇒ 整段退回 `UINT64_MAX`。见 `ActiveRowPool::ReleaseRunByEvidence`。
     *
     * 有界阈值与闸门开启状态**无关**：只要注册表持有退休闸门（创建即有），
     * 有限阈值就能受理，回收由 `CollectRetiredRowPools(已证明完成水位)` 放行。
     */
    bool RetireRowRangeByEvidence(::hgl::scene::GlobalSSBOType type, uint32_t first, uint32_t count)
    {
        if (auto *range_pool = GetRangePool(type))
            return range_pool->ReleaseRangeByEvidence(first, count);
        auto *pool = GetPool(type);
        return pool ? pool->ReleaseRunByEvidence(first, count) : false;
    }

    // ---- 逐实例自定义数据行（rh5-custom-data）----

    /**
     * 申请一行 `InstanceCustomDataPool` 行号，结果由 RAII 租约持有。
     *
     * 行 0 是哨兵（`kInstanceCustomDataNone`），池以 `reserve_rows=1` 建，
     * 因此租约拿到的行号恒 >= 1；失败返回空租约（不占用任何行）。
     */
    GlobalSSBORowRangeLease AcquireCustomDataRow();

    /**
     * 行号是否**当前可用**作为 `custom_data_index`：
     * - 0 = 哨兵（引擎缺省，不读表）⇒ 不可用；
     * - 超出容量 ⇒ 不可用；
     * - 未处于 Active（已归还/从未分配）⇒ 不可用。
     *
     * 用途：发布 `custom_data_index` 前把陈旧行号挡掉，避免 GPU 侧读到别人的行。
     */
    bool IsCustomDataRowUsable(uint32_t row) const
    {
        if (row == ssbo::kInstanceCustomDataNone)
            return false;

        const ::hgl::render::vulkan::ActiveRowPool *pool = GetPool(::hgl::scene::GlobalSSBOType::InstanceCustomDataPool);

        if (!pool || !pool->IsReady())
            return false;

        if (row >= pool->GetRowCapacity())
            return false;

        if (pool->IsPendingRelease(row))
            return false;

        return pool->IsActive(row);
    }

    /**
     * 读取一行 `InstanceCustomDataPool` 的 CPU 权威内容。
     *
     * 仅供受管共享/私有组合行在派生新组合色时读取基础色：先经
     * `IsCustomDataRowUsable` 排除哨兵/越界/已归还/挂起回收的陈旧行号，
     * 再读取行 CPU 视图；任何一步失败都 fail-closed 返回 false。
     */
    bool ReadCustomDataRow(uint32_t row, ssbo::InstanceCustomData &out) const
    {
        if (!IsCustomDataRowUsable(row))
            return false;

        const ::hgl::render::vulkan::ActiveRowPool *pool =
            GetPool(::hgl::scene::GlobalSSBOType::InstanceCustomDataPool);

        if (!pool)
            return false;

        const void *src = pool->RowCPU(row);
        if (!src)
            return false;

        memcpy(&out, src, sizeof(out));
        return true;
    }

    /**
     * 有界退休一行 `InstanceCustomDataPool` 行（rh7-custom-retire）。
     *
     * `custom_data_index` 是**裸行号**（谁都能写，见 `PrimitiveTopologyLedger.h` 的不可拦截
     * 写者说明），所以退休必须带凭据：`submit_serial` 取世界侧
     * `WorldRenderData::GetGraphicsSubmitSerial()`（主图形队列成功提交数，禁止帧计数）。
     * 序号 0 ⇒ 阈值换算成 `UINT64_MAX`，等价于「转永久 pin，等关闭期已证明静默」，
     * 运行期绝不回收仍可能在飞的行。
     *
     * 与 `ReleaseRowRange(type, first, count)` 的分工：那条是普通归还（无凭据 = 永久 pin，
     * 只在关闭期收敛）；本入口在**退休闸门未开**时也能排出有限阈值，回收由
     * `CollectRetiredRowPools(已证明完成水位)` 逐帧放行（`rh7-material-data-retire` 的泵）。
     *
     * fail-closed：行 0 哨兵、无池、池未就绪、越界、非活跃 ⇒ 返回 false 且不改动任何状态。
     * 调用方据此退回 `Release()` 语义 —— 绝不把「退休没受理」当成「已归还」。
     *
     * @return 本次有界退休排期是否被受理。
     */
    bool RetireCustomDataRow(const uint32_t row, const uint64_t submit_serial)
    {
        if (!IsCustomDataRowUsable(row))
            return false;

        return RetireRowRangeBounded(::hgl::scene::GlobalSSBOType::InstanceCustomDataPool, row, 1u,
                                    CustomDataRowRetireEpoch(submit_serial));
    }

    /**
     * 行号此刻是否仍属于该类型的活跃分配（rh7-material-data-retire）。
     *
     * 用途：材质数据块的行号会以裸 `uint32` 形式外泄（`surface_data_index`、
     * `GlobalSSBOBinding.row`、模板表里的 `first + i`）。跨帧再引用前用本入口判一次陈旧，
     * 避免把已归还、已被他人占用的行号继续当自己的行写/读。
     *
     * **局限（须如实说明）**：`ActiveRowPool` 的行号空间没有世代位（底层
     * `ActiveIDManager` 只有 active/idle 两个集合），因此本入口只能证明「此刻该行是活跃的」，
     * 不能证明「还是我那一行」——归还后被复用同一行号时无法区分。真正的 ABA 免疫需要世代
     * 身份，属 `rh7-unpin-gate` / 基础库改动，本节点不冒充已闭环。
     *
     * 类型无池、池未就绪、越界、非活跃（含已挂起延迟回收）⇒ false。
     */
    bool IsRowLive(::hgl::scene::GlobalSSBOType type, uint32_t row) const
    {
        if (row == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            return false;

        if (const auto *range_pool = GetRangePool(type))
        {
            if (!range_pool->IsReady() || row >= range_pool->GetRowCapacity())
                return false;
            return range_pool->IsActive(row);
        }

        const ::hgl::render::vulkan::ActiveRowPool *pool = GetPool(type);

        if (!pool || !pool->IsReady())
            return false;

        if (row >= pool->GetRowCapacity())
            return false;

        return pool->IsActive(row);
    }

    /// 把 count 行原始字节写入区间起点，并整段标脏（一次 MarkDirty，不是 count 次）。
    bool WriteRowRange(::hgl::scene::GlobalSSBOType type, uint32_t first, const void *data, uint32_t count)
    {
        if (auto *range_pool = GetRangePool(type))
        {
            if (!data || count == 0)
                return false;

            if (static_cast<uint64_t>(first) + count > range_pool->GetRowCapacity())
                return false;

            void *dst = range_pool->RowCPU(first);
            if (!dst)
                return false;

            memcpy(dst, data, static_cast<size_t>(range_pool->GetRowBytes()) * count);
            return range_pool->CommitRange(first, count);
        }

        auto *pool = GetPool(type);
        if (!pool || !data || count == 0)
            return false;

        const uint32_t row_bytes = pool->GetRowBytes();
        if (static_cast<uint64_t>(first) + count > pool->GetRowCapacity())
            return false;

        void *dst = pool->RowCPU(first);
        if (!dst)
            return false;

        memcpy(dst, data, static_cast<size_t>(row_bytes) * count);
        return pool->CommitRun(first, count);
    }

    /// 类型化批量写：行宽必须与 T 完全一致（否则跨池强转 = 静默写坏相邻行）。
    template<typename T>
    bool WriteRowRange(::hgl::scene::GlobalSSBOType type, uint32_t first, const T *rows, uint32_t count)
    {
        // 块视图的行指针是 `const uint8 *`。若让它悄悄绑到这个模板，T 会被推成 uint8，
        // 而行距检查必然失败 —— 那是运行期才能发现的蠢错，这里直接变成编译期错误。
        static_assert(sizeof(T) > 1,
                      "按行批量写不支持 1 字节行宽；整块字节写请显式转成 const void *");

        const uint32_t row_bytes = GetRowBytes(type);
        if (row_bytes == 0 || !rows || count == 0)
            return false;

        if (row_bytes != sizeof(T))
        {
            MLogErrorF(ECSCore,"[GlobalSSBOBufferRegistry] WriteRowRange row-size mismatch: type={} expected={} actual={}",
                      hgl::serialize::EnumNameOf(type), sizeof(T), row_bytes);
            return false;
        }

        return WriteRowRange(type, first, static_cast<const void *>(rows), count);
    }

    /// RAII 版本：拿到即占用，离开作用域整段归还。
    GlobalSSBORowRangeLease AcquireRowRangeLease(::hgl::scene::GlobalSSBOType type, uint32_t count);

    /**
     * @brief 把一个物理数据块整块上传：申请区间 → 校验行宽 → 整段拷贝 → 整段标脏。
     *
     * 「文件里的数据块」和「池里的行」之间唯一的口径检查点：块的 `type` 决定进哪个池，
     * 块的 `row_bytes` 必须等于池行宽。任何一项不符都不写，避免按错误行距铺满整池。
     */
    bool UploadMaterialDataBlock(const MaterialDataBlockView &view,
                                 GlobalSSBORowRangeLease &out_lease);

    ::hgl::render::vulkan::Buffer *GetBuffer(::hgl::scene::GlobalSSBOType type) const
    {
        if (const auto *range_pool = GetRangePool(type))
            return range_pool->GetBuffer();
        const auto *pool = GetPool(type);
        return pool ? pool->GetBuffer() : nullptr;
    }

    uint32_t GetCapacity(::hgl::scene::GlobalSSBOType type) const
    {
        if (const auto *range_pool = GetRangePool(type))
            return range_pool->GetRowCapacity();
        const auto *pool = GetPool(type);
        return pool ? pool->GetRowCapacity() : 0;
    }

    uint32_t GetActiveCount(::hgl::scene::GlobalSSBOType type) const
    {
        if (const auto *range_pool = GetRangePool(type))
            return range_pool->GetActiveCount();
        const auto *pool = GetPool(type);
        return pool ? pool->GetActiveCount() : 0;
    }

    GlobalSSBODataAccessor GetAccessor(::hgl::scene::GlobalSSBOType type)
    {
        auto *pool = GetPool(type);
        if (!initialized || !pool || !pool->IsReady() || pool->GetSSBOId() == 0)
        {
            // 三条件逐项打出：否则「未就绪」只能靠猜（initialized / 池就绪 / SSBO id）
            MLogErrorF(ECSCore,"[GlobalSSBOBufferRegistry] Accessor requested before ready: type={}（initialized={} pool={:p} IsReady={} ssbo_id={}）",
                      hgl::serialize::EnumNameOf(type),
                      initialized ? 1 : 0, (const void *)pool,
                      pool ? (pool->IsReady() ? 1 : 0) : 0,
                      pool ? pool->GetSSBOId() : 0u);
            return {};
        }
        return GlobalSSBODataAccessor(pool, type, pool->GetSSBOId());
    }

    template<typename T>
    GlobalSSBODataAccessor GetAccessor()
    {
        GlobalSSBODataAccessor accessor =
            GetAccessor(ssbo::GlobalRowTypeTraits<T>::TYPE);

        if (accessor && accessor.GetRowBytes() != sizeof(T))
        {
            MLogErrorF(ECSCore,"[GlobalSSBOBufferRegistry] Material accessor row-size mismatch: type={} expected={} actual={}",
                hgl::serialize::EnumNameOf(ssbo::GlobalRowTypeTraits<T>::TYPE),
                accessor.GetRowBytes(),
                sizeof(T));
            return {};
        }

        return accessor;
    }

    bool TryGetRowBuffer(uint32_t ssbo_id, GlobalRowBufferInfo &out_info) const;

    // ---- GeometryAABB 平行表（**一号双表**：与 MeshDrawParams 同 ID 索引）----
    //   行号唯一来源 = MeshDrawParams 池（本池不发号，整块 ActivateAllRows 静态划分）；
    //   写入必须与 MeshDrawParams 行**同批成对**（见 Geometry::RegisterMeshDrawParams）。

    /// 行 0 的「始终可见」哨兵半径：radius < 0 ⇒ 剔除侧不得剔除。
    /// 与 A7b 同款安全侧哲学：数据缺失只能表现为「多画一点」，绝不能表现为「物体消失」。
    static constexpr float kAlwaysVisibleRadius = -1.0f;

    /// 写一行 GeometryAABB（id 必须来自 MeshDrawParams 池；越界/行未激活返回 false）
    bool WriteGeometryAABB(uint32_t id,const ::hgl::mtl::GeometryAABB &aabb);

    /// 读一行 GeometryAABB（CPU 侧；未初始化或越界返回 nullptr）
    /// 泛型类型化行读口：越界 / 池未建 / **行宽与 T 不符** ⇒ nullptr（不越界、不跨池强转）。
    /// 与既有三个专用读口同语义：**不做 IsActive 校验**（行池预分配；「未授权」由行 0 哨兵
    /// 与 `authored_flags` 表达，读取未激活行得到的是该行初值/残留，不会崩）。
    template<typename T>
    const T *GetTypedRow(::hgl::scene::GlobalSSBOType type, uint32_t row_id) const
    {
        const ::hgl::render::vulkan::ActiveRowPool *pool = GetPool(type);

        if (!pool || row_id >= pool->GetRowCapacity() || pool->GetRowBytes() != sizeof(T))
            return nullptr;

        return static_cast<const T *>(pool->RowCPU(row_id));
    }

    const ::hgl::mtl::GeometryAABB *GetGeometryAABB(uint32_t id) const;

    /// 读一行 MeshDrawParams（CPU 侧，行号 = geometry_id）。
    /// B3-iii：CPU 侧组 ICB / 批聚簇键一律改读这一行（"CPU 也以这套数据跑"），
    /// 不再依赖每实体那份 `GeometryDataBuffer` / `GeometryDrawRange` CPU 副本。
    const ::hgl::mtl::MeshDrawParams *GetMeshDrawParamsRow(uint32_t geometry_id) const;

    // ---- MeshDrawParams 便捷接口（平滑过渡 GlobalSSBOBufferRegistry） ----

    uint32_t Acquire(const ::hgl::mtl::MeshDrawParams &params)
    {
        uint32_t id = Acquire(::hgl::scene::GlobalSSBOType::MeshDrawParams);
        if (id != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            Write(::hgl::scene::GlobalSSBOType::MeshDrawParams, id, params);
        return id;
    }

    bool Write(uint32_t id, const ::hgl::mtl::MeshDrawParams &params)
    {
        return Write(::hgl::scene::GlobalSSBOType::MeshDrawParams, id, params);
    }

    bool ReleaseID(uint32_t id, uint64_t ready_epoch = UINT64_MAX)
    {
        return ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, id, ready_epoch);
    }

    uint64_t GetMeshDrawParamsGPUBase() const
    {
        return GetGPUBase(::hgl::scene::GlobalSSBOType::MeshDrawParams);
    }

    uint64_t GetRowGPU(uint32_t id) const
    {
        const auto *pool = GetPool(::hgl::scene::GlobalSSBOType::MeshDrawParams);
        return pool ? pool->RowGPU(id) : 0;
    }

    ::hgl::render::vulkan::Buffer *GetMeshDrawParamsBuffer() const
    {
        return GetBuffer(::hgl::scene::GlobalSSBOType::MeshDrawParams);
    }

    // 相机行**已下沉世界级**（`CameraInfoStorage`，16 槽单版本，0 号槽=本世界默认相机）：
    // 本 registry 不再持有 `::hgl::scene::GlobalSSBOType::CameraInfo` 行池、全局相机号位图与 8 相机上限
    // （定稿见 doc/world-addresses-and-camera-model-plan.md §2；旧 API AcquireCamera / ReleaseCamera /
    //  CameraRow / WriteCameraRow / WriteCamera 已随之下线，改由 `CameraInfoStorage` 承担）。

    /// 全部行池的 CommitRow 被拒总次数。契约判据：正常运行恒为 0。
    /// 写入被静默拒绝 = 数据根本没到 GPU —— 这类故障不会让画面崩，只会让数据悄悄不对。
    uint64_t GetCommitRejectCount() const
    {
        uint64_t total = 0;

        for (uint32_t i = 0; i < ::hgl::scene::GlobalSSBOTypeCount; ++i)
        {
            const auto type = static_cast<::hgl::scene::GlobalSSBOType>(i);

            if (const auto *range_pool = GetRangePool(type))
            {
                total += range_pool->GetCommitRejectCount();
                continue;
            }

            const auto *pool = GetPool(type);

            if (pool)
                total += pool->GetCommitRejectCount();
        }

        return total;
    }
};

/**
 * GlobalSSBORowRangeLease —— 「一整段连续行」的 RAII 租约。
 *
 * 与 `GlobalSSBODataAccessor` 的分工：accessor 管**一行**（单个材质/绘制参数），
 * 本类管**一整段连续行**（批量数据块）。区间连续是硬保证 —— 块内第 i 行恒为
 * `GetFirstRow() + i`，调用方不必持有行号表。
 *
 * 语义：构造即占用，析构整段归还；`Release()` 幂等，可提前归还。
 * 注册表退休闸门关闭期间，「归还」由池转为 pin（行号不回到可分配空间），
 * 故本类的任何调用点都不需要自己判断 GPU 是否还在读这块数据。
 */
class GlobalSSBORowRangeLease
{
    GlobalSSBOBufferRegistry *registry = nullptr;
    ::hgl::scene::GlobalSSBOType type = ::hgl::scene::GlobalSSBOType::PBRSurface;
    uint32_t first = ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
    uint32_t count = 0;

    GlobalSSBORowRangeLease(GlobalSSBOBufferRegistry *in_registry,
                            const ::hgl::scene::GlobalSSBOType in_type,
                            const uint32_t in_first,
                            const uint32_t in_count)
        : registry(in_registry)
        , type(in_type)
        , first(in_first)
        , count(in_count)
    {
    }

    void MoveFrom(GlobalSSBORowRangeLease &other) noexcept
    {
        registry = other.registry;
        type = other.type;
        first = other.first;
        count = other.count;

        other.registry = nullptr;
        other.first = ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
        other.count = 0;
    }

    friend class GlobalSSBOBufferRegistry;

public:
    GlobalSSBORowRangeLease() = default;
    ~GlobalSSBORowRangeLease() { Release(); }

    GlobalSSBORowRangeLease(const GlobalSSBORowRangeLease &) = delete;
    GlobalSSBORowRangeLease &operator=(const GlobalSSBORowRangeLease &) = delete;

    GlobalSSBORowRangeLease(GlobalSSBORowRangeLease &&other) noexcept { MoveFrom(other); }
    GlobalSSBORowRangeLease &operator=(GlobalSSBORowRangeLease &&other) noexcept
    {
        if (this != &other)
        {
            Release();
            MoveFrom(other);
        }
        return *this;
    }

    bool IsValid() const
    {
        return registry && first != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && count != 0;
    }

    explicit operator bool() const { return IsValid(); }

    uint32_t GetFirstRow() const { return first; }
    uint32_t GetRowCount() const { return count; }
    uint32_t GetLastRow() const { return IsValid() ? first + count - 1 : ::hgl::render::vulkan::ActiveRowPool::InvalidRowID; }

    ::hgl::scene::GlobalSSBOType GetGlobalSSBOType() const { return type; }

    uint32_t GetSSBOId() const
    {
        return registry ? registry->GetSSBOId(type) : 0;
    }

    /// 块内第 index 行的池行号（越界返回 InvalidRowID）。
    uint32_t RowIDAt(const uint32_t index) const
    {
        return (IsValid() && index < count) ? first + index : ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
    }

    /// 块内第 index 行的全局绑定（供手工建实体路径直接赋给 MaterialRecipe）。
    /// 越界或租约失效返回默认构造的无效绑定。
    GlobalSSBOBinding GetGlobalSSBOBindingAt(const uint32_t index) const
    {
        const uint32_t row = RowIDAt(index);

        if (row == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            return {};

        return {type, GetSSBOId(), row};
    }

    void Release()
    {
        if (registry && first != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && count != 0)
            registry->ReleaseRowRange(type, first, count);

        registry = nullptr;
        first = ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
        count = 0;
    }

    /**
     * 有界退休本段（rh7-material-data-retire），随后清空租约（幂等，清空语义同 `Release()`）。
     *
     * 三个归还入口的分工，别混用：
     * - `Release()`：`ready_epoch = UINT64_MAX` ⇒ 永久 pin，只在关闭期已证明静默时回收；
     *   析构走它（租约失效不等于 GPU 已静默）。
     * - `RetireByEvidence()`：阈值取逐行触碰记账，任一行未记账就整段退回 pin。
     * - 本入口：阈值由调用方按**成功提交序号**换算（见 `MaterialDataRowRetireEpoch`），
     *   不依赖触碰记账接线，运行期即可排期，回收仍只由有限水位线放行。
     *
     * fail-closed：`ready_epoch == 0` 等价于 `Release()` 的 pin 语义（无凭据不排有限阈值）。
     *
     * 与 `RetireByEvidence()` 的一处刻意差异：**受理成功才清空租约**。区间校验失败时行仍
     * 处于活跃状态，若此时丢掉租约就再没人归还它们（永久占用，比 pin 更糟）；保留租约让
     * 调用方还能退回 `Release()`。返回值 = 整段是否受理排期。
     */
    bool RetireBounded(const uint64_t ready_epoch)
    {
        if (!registry || first == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID || count == 0)
            return false;

        if (!registry->RetireRowRangeBounded(type, first, count, ready_epoch))
            return false;

        registry = nullptr;
        first = ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
        count = 0;
        return true;
    }

    /**
     * 按触碰记账退休本段（R7-buffer），随后清空租约（幂等，清空语义同 `Release()`）。
     *
     * 返回是否整段受理。**未记账时等价于 `Release()`**（维持 pin），因此调用方
     * 可以在记账接线尚未覆盖到的路径上先改用本入口，行为不会变激进。
     * 析构仍走 `Release()`：租约失效不等于「GPU 已静默」，只有显式退休才带证据。
     */
    bool RetireByEvidence()
    {
        bool accepted = false;

        if (registry && first != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && count != 0)
            accepted = registry->RetireRowRangeByEvidence(type, first, count);

        registry = nullptr;
        first = ::hgl::render::vulkan::ActiveRowPool::InvalidRowID;
        count = 0;
        return accepted;
    }
};

inline GlobalSSBORowRangeLease GlobalSSBOBufferRegistry::AcquireRowRangeLease(const ::hgl::scene::GlobalSSBOType type,
                                                                             const uint32_t count)
{
    const uint32_t first = AcquireRowRange(type, count);

    if (first == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
    {
        MLogErrorF(ECSCore,"[GlobalSSBOBufferRegistry] AcquireRowRangeLease failed: type={} count={} capacity={}",
                  hgl::serialize::EnumNameOf(type), count, GetCapacity(type));
        return {};
    }

    return GlobalSSBORowRangeLease(this, type, first, count);
}

inline GlobalSSBORowRangeLease GlobalSSBOBufferRegistry::AcquireCustomDataRow()
{
    return AcquireRowRangeLease(::hgl::scene::GlobalSSBOType::InstanceCustomDataPool, 1);
}


} // namespace hgl::scene
