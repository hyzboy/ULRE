#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <hgl/scene/ssbo/InstanceCustomData.h>
#include <hgl/scene/ssbo/BoneMatrix.h>
#include <hgl/scene/ssbo/MeshletRows.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/graph/CameraInfo.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#if ULRE_ENABLE_DEBUG_BRIDGE
#include <hgl/render/vulkan/DebugCaptureQueue.h>
#endif
#include <hgl/debug/DebugChannel.h>
#include <hgl/sync/Atomic.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::scene
{

namespace
{
    static constexpr GlobalSSBOConfig kGlobalSSBOConfigs[::hgl::scene::GlobalSSBOTypeCount] =
    {
        { ::hgl::scene::GlobalSSBOType::MeshDrawParams,       "MeshDrawParams",       sizeof(::hgl::mtl::MeshDrawParams), 16384u, 1u },
        { ::hgl::scene::GlobalSSBOType::PBRSurface,          "PBRSurface",          sizeof(ssbo::PBRSurfaceRow), 1024u, 1u },
        { ::hgl::scene::GlobalSSBOType::EmissiveSurface,     "EmissiveSurface",     sizeof(ssbo::EmissiveSurfaceRow), 1024u, 1u },
        { ::hgl::scene::GlobalSSBOType::TransmissionSurface, "TransmissionSurface", sizeof(ssbo::TransmissionSurfaceRow), 1024u, 1u },
        // Filament 高级材质扩展行（64B 超集：前 32B 与 PBRSurfaceRow 同构）。
        // 与 TransmissionSurface 同款口径：数据先行注册，shader 消费侧随领域契约接入。
        { ::hgl::scene::GlobalSSBOType::PBRAdvancedSurface,  "PBRAdvancedSurface",  sizeof(ssbo::PBRAdvancedSurfaceRow), 1024u, 1u },
        // 与 MeshDrawParams **同 ID 索引**的平行表（一号双表）：容量必须与主表一致（InitializePools 有断言），
        // 行号唯一来源 = MeshDrawParams 池 ⇒ 本池从不 Acquire，只被静态写入。
        // reserve_rows 必须为 **0**：ActivateAllRows 的前提就是「调用时行号空间为空」，
        // 预留行会让首批 512 号相对 start 偏移导致 fail（实测：reserve=1 时只激活 513 行）。
        // 行 0 的「始终可见」哨兵由写入侧显式写（B3-ii），不靠预留。
        { ::hgl::scene::GlobalSSBOType::GeometryAABB,        "GeometryAABB",        sizeof(::hgl::mtl::GeometryAABB),  16384u, 0u },
        // （原 MaterialData 组件行池已退役 —— 材质数据是每实体 CPU 授权状态，
        //  落 MaterialAuthoringSideTable（键 = EntityID）；GPU 只经 BDA 读内容行，从不读组件行。）
        // GPU 常驻模型模板池（plan T1）：模板 = 一行，部件 = ModelPartPool 的连续区间。
        // 两池 reserve_rows = 1 ⇒ 行 0 恒为「无模板 / 无部件」哨兵（kInvalidModelTemplateID）。
        // 容量为初始预算（4096 模型 × 16384 部件 ≈ 512K + 2M 行字节），不够再调表，不改结构。
        { ::hgl::scene::GlobalSSBOType::ModelTemplatePool,   "ModelTemplatePool",   sizeof(ssbo::ModelTemplateRow), 4096u,  1u },
        { ::hgl::scene::GlobalSSBOType::ModelPartPool,       "ModelPartPool",       sizeof(ssbo::ModelPartRow),     16384u, 1u },
        // T6.2：实例自定义数据池（微调颜色/不透明度，16 B 行）。reserve_rows = 1 ⇒ 行 0 为缺省哨兵。
        { ::hgl::scene::GlobalSSBOType::InstanceCustomDataPool, "InstanceCustomDataPool", sizeof(ssbo::InstanceCustomData), 16384u, 1u },
        // Meshlet 明细池预算（C3-3 实测上调）：单个参考资产 nordic_forest_rock_small（10950 meshlet）
        // 就要 vertex 1,585,867 行 / triangle 2,065,796 行，原 1,048,576 行连一份都放不下，
        // 两 Geometry 共享池对拍需 ×2。仍是「调表不改结构」（见上方 ModelTemplatePool 注释）。
        { ::hgl::scene::GlobalSSBOType::MeshletVertexPool, "MeshletVertexPool", sizeof(ssbo::MeshletVertexRow), 4194304u, 0u },
        { ::hgl::scene::GlobalSSBOType::MeshletTrianglePool, "MeshletTrianglePool", sizeof(ssbo::MeshletTriangleRow), 8388608u, 0u },
        // C1：Cluster DAG 全量表。行号 = 稳定 cluster / group ID（不用发布行号），
        // 因此 C2/C3 的 cut 可以按 ID 直接寻址；描述符行只指向上面 Meshlet*Vertex/Triangle 池的同一段数据。
        { ::hgl::scene::GlobalSSBOType::ClusterMetaPool,       "ClusterMetaPool",       sizeof(ssbo::ClusterMetaRow),       262144u, 0u },
        { ::hgl::scene::GlobalSSBOType::ClusterDescriptorPool, "ClusterDescriptorPool", sizeof(ssbo::MeshletDescriptorRow), 262144u, 0u },
        { ::hgl::scene::GlobalSSBOType::ClusterBoundsPool,     "ClusterBoundsPool",     sizeof(ssbo::MeshletBoundsRow),     262144u, 0u },
        { ::hgl::scene::GlobalSSBOType::ClusterGroupPool,      "ClusterGroupPool",      sizeof(ssbo::ClusterGroupRow),       65536u, 0u },
        { ::hgl::scene::GlobalSSBOType::ClusterMemberPool,     "ClusterMemberPool",     sizeof(ssbo::ClusterMemberRow),    1048576u, 0u },
        // AMD DGF：1 Cluster = 1 个 128B 块（DGF 模式几何明细，ArenaRangePool 连续区间）。
        { ::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool,   "ClusterDgfBlockPool",   sizeof(ssbo::DgfBlockRow),         262144u, 0u },
        // C3-W5：第二个**一号双表**（与 MeshDrawParams 同 ID 索引，行号 = geometry_id）。
        // 与 GeometryAABB 同款：reserve_rows = 0（ActivateAllRows 要求行号空间为空），本池从不 Acquire。
        // 容量必须与 MeshDrawParams 主表一致（InitializePools 有不变量断言）。
        { ::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool,"ClusterGeometryBasePool",sizeof(ssbo::ClusterGeometryBaseRow),16384u, 0u },
        // Phase 3：蒙皮矩阵池（64 B/行，单个列主序 mat4）。reserve_rows = 1 ⇒ 行 0 为无效哨兵。
        { ::hgl::scene::GlobalSSBOType::BoneMatrixPool,         "BoneMatrixPool",         sizeof(ssbo::BoneMatrixRow),       16384u, 1u },
        // Fixed compile-time budgets include the reserved row: 4096 usable curves, 262144 usable section rows.
        { ::hgl::scene::GlobalSSBOType::SplineCurvePool,        "SplineCurvePool",        sizeof(ssbo::SplineCurveRow),        4097u, 1u },
        { ::hgl::scene::GlobalSSBOType::SplineSectionPool,      "SplineSectionPool",      sizeof(ssbo::SplineSectionRow),    262145u, 1u },
    };

    /// 配置表覆盖性（遍历全枚举，不手列清单）：聚合数组缺一项**不会编译报错**（值初始化），
    /// 会以 row_bytes=0 建池失败 —— 那是运行期才显形，所以在这里编译期先钉死。
    constexpr bool GlobalSSBOConfigTableValid() noexcept
    {
        for (uint32_t i = 0; i < ::hgl::scene::GlobalSSBOTypeCount; ++i)
        {
            const GlobalSSBOConfig &config = kGlobalSSBOConfigs[i];

            if (config.name == nullptr
             || config.row_bytes == 0
             || config.default_capacity == 0
             || static_cast<uint32_t>(config.type) != i)   // 表序必须 = 枚举序（GetPool(type) 按下标直取）
                return false;
        }

        return true;
    }
    static_assert(GlobalSSBOConfigTableValid(),
        "kGlobalSSBOConfigs 必须逐项覆盖 ::hgl::scene::GlobalSSBOType（表序 = 枚举序、row_bytes/capacity 非零）");

    // rh7-geometry-retire：模板→几何出边的原因标签。
    //
    // 它参与 `Register` 的幂等键 (dependent, dependency, reason)，因此字面量一旦改动，
    // 同一次运行内已登记的边就再也摘不掉（摘边走 `RemoveAllAsDependent` 按 dependent
    // 整体摘，不受影响；但任何按 reason 精确移除的用法会失配）。稳定字符串，勿改。
    constexpr const char kModelTemplateGeometryReason[] = "template.geometry";
}

GRAPH_MODULE_CONSTRUCT(GlobalSSBOBufferRegistry)
{
    instance_generation = NextInstanceGeneration();

    // R1：模板行槽表属于**本注册表实例**的独立注册域。实例重建必然换新域，
    // 因此旧实例发过的 ModelTemplateHandle 不可能命中重建后的行。
    model_template_slots.BindDomain(
        GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));
}

GlobalSSBOBufferRegistry::~GlobalSSBOBufferRegistry()
{
    // 遥测：注销发布者，必须在槽表销毁前完成（账本登记的是槽表地址）。
    GetResourceTelemetryLedger().Unpublish(this);

    // rh7-geometry-retire：域即将关闭 ⇒ 旧句柄此后不再存活，依赖图的关闭普查会把它们
    // 当作「身份已死的依赖者」而拒关（`Close` 在仍有边时被拒）。这里逐个在世模板身份
    // 摘边，保证本注册表消失后图上不残留幽灵出边。必须在 `CloseDomain` 之前 ——
    // 关域之后 `FindHandle` 拿不到可核对的身份。
    RemoveAllModelTemplateGeometryEdges();

    // R1：注册表消失后，旧 ModelTemplateHandle 必须确定地解析失败。
    model_template_slots.CloseDomain();
}

uint64_t GlobalSSBOBufferRegistry::NextInstanceGeneration()
{
    static hgl::atom<uint64_t> g_instance_seq{0u};
    return g_instance_seq.fetch_add(1u) + 1u;   // 从 1 起号，0 表示「从未注册」
}

void GlobalSSBOBufferRegistry::OnGraphicsContextChanged(GraphicsContext *gc)
{
    if (!gc || initialized || gpu_detached)
        return;

    if (!InitializePools())
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Failed to initialize global SSBO pools");
    }
}

BufferHandle GlobalSSBOBufferRegistry::DetachGlobalAddressesTable()
{
    // 先注销诊断注册，再解挂视图和交还句柄快照（否则能力表/快照会持有悬空指针）。
#if ULRE_ENABLE_DEBUG_BRIDGE
    if (global_addresses_capture_id)
    {
        ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(global_addresses_capture_id);
        global_addresses_capture_id = 0;
    }
#endif

    if (global_addresses_table)
    {
        delete global_addresses_table;
        global_addresses_table = nullptr;
    }

    BufferHandle handle;
    if (global_addresses_table_buffer)
    {
        // 在载荷仍存活时取句柄快照；此后所有归还只能使用该值身份。
        handle = global_addresses_table_buffer->GetHandle();
        global_addresses_table_buffer = nullptr;
    }
    global_addresses_addr = 0;
    return handle;
}

void GlobalSSBOBufferRegistry::DetachGlobalAddressesTableForClose()
{
    gpu_detached = true;
    (void)DetachGlobalAddressesTable();
}

void GlobalSSBOBufferRegistry::Release()
{
    // 遥测：池拆完后模板行槽表不再有真实内容，发布者必须先注销（幂等）。
    GetResourceTelemetryLedger().Unpublish(this);

    // rh7-geometry-retire：与析构同源 —— 行号即将随池 Reset 一起消失，先把在世模板身份
    // 登记的全部出边摘净，否则旧句柄会在「行已没了」之后继续 pin 住几何（假 blocker）。
    RemoveAllModelTemplateGeometryEdges();

    // 池即将拆除：模板行句柄必须整体失效（此后再解析一律 0，消费方 fail-closed）。
    model_template_slots.InvalidateAll();

    const BufferHandle addresses_handle = DetachGlobalAddressesTable();
    if (addresses_handle.IsValid())
    {
        if (auto *gc = GetGraphicsContext())
        {
            if (auto *bm = gc->GetBufferManager())
            {
                if (bm->ReleaseDeviceBuffer(addresses_handle) == BufferReleaseStatus::Failed)
                    MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] GlobalAddressesTable 释放请求未被受理，责任仍由调用方承担");
            }
        }
    }

    for (uint32_t index = 0; index < ::hgl::scene::GlobalSSBOTypeCount; ++index)
    {
        // 模块销毁前把还挂在 pin 队列里的行报出来：这些行号随池 Reset 一起消失，
        // 若此处非 0，说明关闭流程没有走到「证明静默后回收」那一步（退休被拒绝）。
        const auto type = static_cast<::hgl::scene::GlobalSSBOType>(index);
        const uint32_t pending = IsArenaRangePoolType(type)
            ? range_pools[index].GetPendingReleaseCount()
            : pools[index].GetPendingReleaseCount();
        if (pending)
        {
            const uint32_t ssbo = IsArenaRangePoolType(type)
                ? range_pools[index].GetSSBOId()
                : pools[index].GetSSBOId();
            MLogWarningF(SceneModule,"[GlobalSSBOBufferRegistry] 销毁时仍有 {} 行处于 pin 状态未回收（ssbo_id={}）",
                        pending, ssbo);
        }

#if ULRE_ENABLE_DEBUG_BRIDGE
        if (pool_capture_ids[index])
        {
            ::hgl::render::vulkan::DebugCaptureQueue::UnregisterTarget(pool_capture_ids[index]);
            pool_capture_ids[index] = 0;
        }
#endif
        if (IsArenaRangePoolType(type))
            range_pools[index].Reset();
        else
            pools[index].Reset();
    }

    initialized = false;

    // 代前进：所有还持有旧代的 Geometry/退休记录从此**不可能**再把行号还给这些池。
    // 池已 Reset，旧行号失去意义 ⇒ 这是「注册表被重建」的唯一可靠信号，
    // 让 R4-d 的防悬空校验能报错而不是静默空操作。
    instance_generation = NextInstanceGeneration();
}

// ---- 模板 → 几何 依赖边（rh7-geometry-retire / R5-c3 图强制）----

ModelTemplateGeometryBind GlobalSSBOBufferRegistry::BindModelTemplateGeometry(
    uint32_t template_id, const hgl::GeometryHandle &geometry_handle)
{
    // 判定顺序即优先级：先问「这套机制在不在场」，再问「哪一端缺身份」，最后才是真拒绝。
    // 未绑定依赖图时必须先返回 Unavailable —— 早期启动阶段 / 未接入图的路径（含全部
    // 离屏台架）不得因为一条本来就不存在的边而被判成失败。
    if (dependency_graph == nullptr)
        return ModelTemplateGeometryBind::Unavailable;

    // 几何没有注册表身份 = 同步手工来源（gizmo / sprite / 天空盒那类裸 Geometry）。
    // 这类几何不经 GeometryAssetRegistry 退休，也就没有「模板先注销、几何后退休」的
    // 顺序问题，无需登记；不得把它当错误，否则会把既有可用路径改坏。
    if (!geometry_handle.IsValid())
        return ModelTemplateGeometryBind::NoIdentity;

    // 行号非法 / 已归还 / 已换代 ⇒ 模板身份本身不存在，边无处挂靠。
    // 这是调用方的错误（它声称刚建好了模板），必须让调用方回滚模板而不是静默放过。
    const ModelTemplateHandle handle = GetModelTemplateHandle(template_id);
    if (!handle.IsValid())
        return ModelTemplateGeometryBind::Rejected;

    // 幂等：同三元组已存在时 Register 复用既有边并返回成功（重复构建同一模板不会叠加）。
    // 跨 kind/domain 登记是常态（模板域依赖几何域），PolicyCompatible 明确放行。
    if (!dependency_graph->Add(ResourceRef::Of(handle), ResourceRef::Of(geometry_handle),
                               kModelTemplateGeometryReason))
    {
        return ModelTemplateGeometryBind::Rejected;
    }

    return ModelTemplateGeometryBind::Bound;
}

void GlobalSSBOBufferRegistry::RemoveModelTemplateGeometryEdges(const ModelTemplateHandle &handle)
{
    if (dependency_graph == nullptr || !handle.IsValid())
        return;

    uint32 stale_leases = 0u;
    const int removed = dependency_graph->RemoveAllAsDependent(ResourceRef::Of(handle), &stale_leases);

    // 手动登记的边只能由本处摘除，摘不掉就是图与槽表失去同步（模板早于图消失）。
    // 租约残留说明还有字段借用引用这条边 —— 那是借用者未在模板注销前归还，属真实缺陷。
    if (stale_leases != 0u)
    {
        MLogWarningF(SceneModule,"[GlobalSSBOBufferRegistry] 模板注销时 {} 条依赖边仍有未归还租约（row={}）",
                    removed, ResolveModelTemplateID(handle));
    }
}

void GlobalSSBOBufferRegistry::RemoveAllModelTemplateGeometryEdges()
{
    if (dependency_graph == nullptr)
        return;

    // TakeAllAlive 只读扫描（仅把在世槽载荷追加进 out，不改 alive 位、不摘载荷），
    // 因此可安全地跑在 CloseDomain / InvalidateAll 之前。
    ValueArray<ModelTemplateSlot *> alive;
    model_template_slots.TakeAllAlive(alive);

    for (int i = 0; i < alive.GetCount(); ++i)
        RemoveModelTemplateGeometryEdges(model_template_slots.FindHandle(alive[i]));
}

bool GlobalSSBOBufferRegistry::InitializeHostBackedForTest(uint32_t part_reserve_rows)
{
    if (initialized)
        return false;

    // 离屏测试支点：仅建模型模板/部件/实例自定义数据三池的 CPU 宿主行空间（无 VkDevice）。
    // 行生命周期 / 身份 / 延迟退休 / 收割与真机同源；不建全局地址表、不接诊断快照。
    // 自定义数据池在此建池，是为了让 rh7-custom-retire 的「排阈值 → 水位放行 → 行复用」
    // 全链路可在无 GPU 下执行；生产路径仍走 CreatePool（真机带 buffer 与全局地址导出）。
    const ::hgl::scene::GlobalSSBOType types[] = { ::hgl::scene::GlobalSSBOType::ModelTemplatePool,
                                     ::hgl::scene::GlobalSSBOType::ModelPartPool,
                                     ::hgl::scene::GlobalSSBOType::InstanceCustomDataPool };
    for (const ::hgl::scene::GlobalSSBOType type : types)
    {
        const GlobalSSBOConfig &config = kGlobalSSBOConfigs[static_cast<uint32_t>(type)];
        auto *pool = GetPool(type);
        if (!pool)
            return false;

        const uint32_t reserve = (type == ::hgl::scene::GlobalSSBOType::ModelPartPool)
            ? part_reserve_rows : config.reserve_rows;

        // 与 CreatePool 同口径：先挂闸门再建池，归还点受退休 pin 保护。
        pool->SetRetireGate(&retire_gate);
        const uint32_t ssbo_id = ::hgl::mtl::MakeRecipeSSBOId(static_cast<uint32_t>(type) + 1u);
        if (!pool->CreateHostBacked(AnsiString("Global:") + config.name,
                                    config.row_bytes,
                                    config.default_capacity,
                                    ssbo_id,
                                    reserve))
        {
            MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Host-backed pool creation failed: {}", config.name);
            return false;
        }
        if (!pool->IsReady())
        {
            MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Host-backed pool not ready: {}", config.name);
            return false;
        }
    }

    initialized = true;
    return true;
}

bool GlobalSSBOBufferRegistry::CreatePool(const GlobalSSBOConfig &config)
{
    const uint32_t ssbo_id = ::hgl::mtl::MakeRecipeSSBOId(static_cast<uint32_t>(config.type) + 1u);
    const AnsiString pool_name = AnsiString("Global:") + config.name;
    ::hgl::render::vulkan::Buffer *created_buffer = nullptr;

    if (IsArenaRangePoolType(config.type))
    {
        auto *pool = GetRangePool(config.type);
        if (!pool || pool->GetBuffer())
            return false;

        pool->SetRetireGate(&retire_gate);

        if (!pool->Create(GetDevice(),
                          pool_name,
                          config.row_bytes,
                          config.default_capacity,
                          ssbo_id,
                          config.reserve_rows))
        {
            MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Arena pool creation failed: {}", config.name);
            return false;
        }

        if (!pool->IsReady())
        {
            MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Arena pool not ready after create: {}", config.name);
            return false;
        }

        created_buffer = pool->GetBuffer();
    }
    else
    {
        auto *pool = GetPool(config.type);
        if (!pool || pool->GetBuffer())
            return false;

        // 先挂闸门再建池：Create 之后的任何归还点（含失败回滚）都受退休 pin 保护。
        pool->SetRetireGate(&retire_gate);

        if (!pool->Create(GetDevice(),
                          pool_name,
                          config.row_bytes,
                          config.default_capacity,
                          ssbo_id,
                          config.reserve_rows))
        {
            MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Pool creation failed: {}", config.name);
            return false;
        }

        // 基行可见性断言（见类注释「可见性证明链」）：cpu_base / gpu_base 都成立才允许对外发号，
        // 否则后续 RowCPU 写行会静默落到空指针，行复用也就无从证明可见。
        if (!pool->IsReady())
        {
            MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Pool not ready after create (no mapped base row): {}", config.name);
            return false;
        }

        created_buffer = pool->GetBuffer();
    }

    // P4：行池缓冲（CreateArenaBuffer，含 TRANSFER_SRC）接入诊断快照能力表。
    // 设备级全局资源 ⇒ owner_world=0；DebugBridge 关闭时 RegisterBuffer 内部直接返回 0。
#if ULRE_ENABLE_DEBUG_BRIDGE
    pool_capture_ids[static_cast<uint32_t>(config.type)] =
        ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(created_buffer, pool_name.c_str());
#endif

    return true;
}

bool GlobalSSBOBufferRegistry::InitializeGlobalAddressesTable()
{
    if (gpu_detached)
        return false;

    if (global_addresses_table)
        return true;

    auto *gc = GetGraphicsContext();
    if (!gc)
        return false;

    auto *bm = gc->GetBufferManager();
    if (!bm)
        return false;

    // BDA：必须以 SHADER_DEVICE_ADDRESS usage 创建才拿得到设备地址（CreateUBO 的额外
    // usage 位是 0）；分配策略（ReBAR/暂存）由 usage 位派生，StructView 的写入路径不变。
    // 全局地址表单份：只含设备级稳定池地址，不按帧槽复制。
    global_addresses_table_buffer =
        bm->CreateSSBO("GlobalAddressesTable", VkDeviceSize(kGlobalAddressesSlotStride));
    if (!global_addresses_table_buffer)
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Failed to create GlobalAddressesTable buffer");
        return false;
    }

    global_addresses_table_buffer->SetUpdateClass(::hgl::render::vulkan::BufferUpdateClass::Default);
    global_addresses_table = ::hgl::render::vulkan::StructView<GlobalAddresses>::Create(global_addresses_table_buffer, false);
    if (!global_addresses_table)
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Failed to create StructView for GlobalAddressesTable");
        return false;
    }

    global_addresses_addr =
        gc->GetDevice()->GetBufferDeviceAddressAligned16(global_addresses_table_buffer->GetBuffer());
    if (global_addresses_addr == 0)
    {
        // 地址缺失 = shader 解引用 0 基址 = UB / 设备丢失（0 VUID 判据抓不到）⇒ fail-fast
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] GlobalAddressesTable 取不到设备地址（16B 对齐 / usage 检查）");
        return false;
    }

    global_addresses_global = GlobalAddresses{};
    global_addresses_global.addr_mesh_draw_params_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::MeshDrawParams);
    global_addresses_global.addr_geometry_aabb         = GetGPUBase(::hgl::scene::GlobalSSBOType::GeometryAABB);
    global_addresses_global.addr_pbr_surface          = GetGPUBase(::hgl::scene::GlobalSSBOType::PBRSurface);
    global_addresses_global.addr_emissive_surface     = GetGPUBase(::hgl::scene::GlobalSSBOType::EmissiveSurface);
    global_addresses_global.addr_transmission_surface = GetGPUBase(::hgl::scene::GlobalSSBOType::TransmissionSurface);
    global_addresses_global.addr_pbr_advanced_surface = GetGPUBase(::hgl::scene::GlobalSSBOType::PBRAdvancedSurface);
    global_addresses_global.addr_color_palette        = 0;   // 由 ColorPaletteSystem 注册（UpdateColorPaletteAddress）
    global_addresses_global.addr_model_template_pool  = GetGPUBase(::hgl::scene::GlobalSSBOType::ModelTemplatePool);
    global_addresses_global.addr_model_part_pool      = GetGPUBase(::hgl::scene::GlobalSSBOType::ModelPartPool);
    global_addresses_global.addr_instance_custom_data = GetGPUBase(::hgl::scene::GlobalSSBOType::InstanceCustomDataPool);
    global_addresses_global.addr_meshlet_vertex_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::MeshletVertexPool);
    global_addresses_global.addr_meshlet_triangle_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::MeshletTrianglePool);
    global_addresses_global.addr_cluster_meta_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterMetaPool);
    global_addresses_global.addr_cluster_descriptor_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool);
    global_addresses_global.addr_cluster_bounds_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterBoundsPool);
    global_addresses_global.addr_cluster_group_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterGroupPool);
    global_addresses_global.addr_cluster_member_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterMemberPool);
    global_addresses_global.addr_cluster_dgf_block_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool);
    global_addresses_global.addr_cluster_geometry_base_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool);
    global_addresses_global.addr_bone_matrix_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::BoneMatrixPool);
    global_addresses_global.addr_spline_curve_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::SplineCurvePool);
    global_addresses_global.addr_spline_section_pool = GetGPUBase(::hgl::scene::GlobalSSBOType::SplineSectionPool);

    // 每帧槽字段（sky / viewport / shadow）在各自 buffer 就绪后由 Set*Address 填；先整表清 0。
    global_addresses_slots[0] = GlobalAddressesSlot{};

    CommitAllSlots();

    // P4：全局地址表（CreateSSBO，含 TRANSFER_SRC）接入诊断快照能力表（设备级 ⇒ owner_world=0）。
#if ULRE_ENABLE_DEBUG_BRIDGE
    global_addresses_capture_id =
        ::hgl::render::vulkan::DebugCaptureQueue::RegisterBuffer(global_addresses_table_buffer, "GlobalAddressesTable");
#endif

    return true;
}

uint64_t GlobalSSBOBufferRegistry::GetGlobalAddressesAddress() const
{
    return gpu_detached ? 0 : global_addresses_addr;
}

bool GlobalSSBOBufferRegistry::CommitSlot()
{
    if (gpu_detached || !global_addresses_table)
        return false;

    auto *base = reinterpret_cast<uint8_t *>(global_addresses_table->Data());
    if (!base)
        return false;

    auto *dst = reinterpret_cast<GlobalAddresses *>(base);

    GlobalAddresses want = global_addresses_global;
    want.addr_viewport = global_addresses_slots[0].viewport;

    if (memcmp(dst, &want, sizeof(GlobalAddresses)) == 0)
        return false;

    *dst = want;
    global_addresses_table->Commit();
    return true;
}

bool GlobalSSBOBufferRegistry::CommitAllSlots()
{
    return CommitSlot();
}

void GlobalSSBOBufferRegistry::UpdateColorPaletteAddress(uint64_t addr_color_palette)
{
    if (gpu_detached)
        return;

    // 全局字段（构造期写入、长期有效）⇒ 整表所有槽一起更新。
    if (global_addresses_global.addr_color_palette == addr_color_palette)
        return;

    global_addresses_global.addr_color_palette = addr_color_palette;

    CommitAllSlots();
}

void GlobalSSBOBufferRegistry::SetViewportAddress(uint64_t addr)
{
    if (gpu_detached || global_addresses_slots[0].viewport == addr)
        return;

    global_addresses_slots[0].viewport = addr;
    CommitSlot();
}

bool GlobalSSBOBufferRegistry::InitializePools()
{
    if (gpu_detached)
        return false;

    if (initialized)
        return true;

    for (uint32_t index = 0; index < ::hgl::scene::GlobalSSBOTypeCount; ++index)
    {
        if (!CreatePool(kGlobalSSBOConfigs[index]))
        {
            Release();
            return false;
        }
    }

    // 相机行已下沉世界级（CameraInfoStorage）：本 registry 不再有 ::hgl::graph::CameraInfo 行池
    //（WorldAddresses 表随世界各自创建，见 ECSContext）。

    // ── 一号双表（B3-i）：GeometryAABB 与 MeshDrawParams 同 ID 索引 ──
    // 同构是**结构保证**，不是两个池碰巧一致：AABB 池从不发号（Acquire），只把 [0, capacity)
    // 整块置 Active，行号唯一来源 = MeshDrawParams 池 ⇒ 用 geometry_id 取两表必然同一行。
    auto *mdp_pool  = GetPool(::hgl::scene::GlobalSSBOType::MeshDrawParams);
    auto *aabb_pool = GetPool(::hgl::scene::GlobalSSBOType::GeometryAABB);

    if (!mdp_pool || !aabb_pool
     || !aabb_pool->ActivateAllRows()
     || mdp_pool->GetRowCapacity() != aabb_pool->GetRowCapacity()
     || aabb_pool->GetActiveCount() != aabb_pool->GetRowCapacity())
    {
        // 容量/行空间不一致 = 同号取到别人家的 AABB（GPU 剔除静默错剔除，画面上什么都看不出来）⇒ fail-fast
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] 一号双表不变量失败：MeshDrawParams rows={} AABB rows={} active={}",
                  mdp_pool  ? mdp_pool->GetRowCapacity()  : 0u,
                  aabb_pool ? aabb_pool->GetRowCapacity() : 0u,
                  aabb_pool ? aabb_pool->GetActiveCount() : 0u);
        Release();
        return false;
    }

    // 行 0 哨兵：radius < 0 = 始终可见（缺 AABB 数据不得导致物体被静默剔除）
    ::hgl::mtl::GeometryAABB sentinel{};
    sentinel.center[3] = kAlwaysVisibleRadius;

    if (!WriteGeometryAABB(0u,sentinel))
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] GeometryAABB 行 0 哨兵写入失败（一号双表未就位）");
        Release();
        return false;
    }

    MLogInfoF(SceneModule,"[GlobalSSBOBufferRegistry] 一号双表就位：GeometryAABB 与 MeshDrawParams 同 ID 索引 rows={}（AABB {} B/行）aabb_bda=0x{:x}",
             aabb_pool->GetRowCapacity(),
             aabb_pool->GetRowBytes(),
             static_cast<unsigned long long>(aabb_pool->GetGPUBase()));

    // ── 一号双表（C3-W5）：ClusterGeometryBasePool 与 MeshDrawParams 同 ID 索引 ──
    // 与 AABB 同一不变量：本池从不发号 ⇒ 整块置 Active；行号唯一来源 = MeshDrawParams 池，
    // 因此容量必须一致，否则「同号取到别人的基址」= 生成内核静默读到别家几何的表。
    auto *base_pool = GetPool(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool);

    if (!base_pool
     || !base_pool->ActivateAllRows()
     || mdp_pool->GetRowCapacity() != base_pool->GetRowCapacity()
     || base_pool->GetActiveCount() != base_pool->GetRowCapacity())
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] Cluster 基址表不变量失败：MeshDrawParams rows={} base rows={} active={}",
                  mdp_pool  ? mdp_pool->GetRowCapacity()  : 0u,
                  base_pool ? base_pool->GetRowCapacity() : 0u,
                  base_pool ? base_pool->GetActiveCount() : 0u);
        Release();
        return false;
    }

    // 行 0 哨兵：cluster_count = 0 ⇒ 「该 geometry_id 无 DAG」，生成内核据此跳过（缺数据不得误读池）
    const ssbo::ClusterGeometryBaseRow base_sentinel{};

    if (!Write(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool, 0u, base_sentinel))
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] ClusterGeometryBase 行 0 哨兵写入失败（一号双表未就位）");
        Release();
        return false;
    }

    MLogInfoF(SceneModule,"[GlobalSSBOBufferRegistry] 一号双表就位：ClusterGeometryBase rows={}（{} B/行）base_bda=0x{:x}",
             base_pool->GetRowCapacity(),
             base_pool->GetRowBytes(),
             static_cast<unsigned long long>(base_pool->GetGPUBase()));

    if (!InitializeGlobalAddressesTable())
    {
        Release();
        return false;
    }

    initialized = true;
    return true;
}

bool GlobalSSBOBufferRegistry::TryGetRowBuffer(
    const uint32_t ssbo_id,
    GlobalRowBufferInfo &out_info) const
{
    if (ssbo_id == 0)
        return false;

    for (uint32_t index = 0; index < ::hgl::scene::GlobalSSBOTypeCount; ++index)
    {
        const auto gtype = static_cast<::hgl::scene::GlobalSSBOType>(index);

        if (IsArenaRangePoolType(gtype))
        {
            const auto &pool = range_pools[index];
            if (pool.GetSSBOId() != ssbo_id || !pool.GetBuffer())
                continue;

            out_info.global_ssbo_type = gtype;
            out_info.cpu_base = pool.GetCPUBase();
            out_info.gpu_base = pool.GetGPUBase();
            out_info.row_bytes = pool.GetRowBytes();
            out_info.row_capacity = pool.GetRowCapacity();
            out_info.buffer = pool.GetBuffer();
            return true;
        }

        const auto &pool = pools[index];
        if (pool.GetSSBOId() != ssbo_id || !pool.GetBuffer())
            continue;

        out_info.global_ssbo_type = gtype;
        out_info.cpu_base = pool.GetCPUBase();
        out_info.gpu_base = pool.GetGPUBase();
        out_info.row_bytes = pool.GetRowBytes();
        out_info.row_capacity = pool.GetRowCapacity();
        out_info.buffer = pool.GetBuffer();
        return true;
    }

    return false;
}

bool GlobalSSBOBufferRegistry::WriteGeometryAABB(const uint32_t id,const ::hgl::mtl::GeometryAABB &aabb)
{
    auto *pool = GetPool(::hgl::scene::GlobalSSBOType::GeometryAABB);

    if (!pool || !pool->IsReady() || id >= pool->GetRowCapacity() || !pool->IsActive(id))
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] WriteGeometryAABB 拒绝：id={} capacity={} active={}（一号双表要求行号来自 MeshDrawParams 池）",
                  id,
                  pool ? pool->GetRowCapacity() : 0u,
                  (pool && pool->IsActive(id)) ? 1 : 0);
        return false;
    }

    auto *row = static_cast<::hgl::mtl::GeometryAABB *>(pool->RowCPU(id));
    if (!row)
        return false;

    *row = aabb;

    // 每次行写入留痕（几何创建期各一次，量级 = 场景几何数）：一号双表的**运行期证据**
    // 默认静默，ULRE_DEBUG.toml 的 channels.upload = true 打开
    if (ULRE_DEBUG_ON(Upload))
        MLogInfoF(SceneModule,"[GlobalSSBOBufferRegistry] GeometryAABB 行写入 id={} radius={:.4f} center=({:.3f},{:.3f},{:.3f}) extents=({:.3f},{:.3f},{:.3f})",
                 id, aabb.center[3],
                 aabb.center[0], aabb.center[1], aabb.center[2],
                 aabb.extents[0], aabb.extents[1], aabb.extents[2]);

    return pool->CommitRow(id);
}

bool GlobalSSBOBufferRegistry::UploadMaterialDataBlock(const MaterialDataBlockView &view,
                                                      GlobalSSBORowRangeLease &out_lease)
{
    out_lease.Release();

    if (!view.IsValid())
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] UploadMaterialDataBlock 拒绝：数据块视图非法（type={} row_bytes={} rows={}）",
                  hgl::serialize::EnumNameOf(view.type), view.row_bytes, view.row_count);
        return false;
    }

    auto *pool = GetPool(view.type);
    if (!pool || !pool->IsReady())
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] UploadMaterialDataBlock 拒绝：{} 行池未就绪",
                  hgl::serialize::EnumNameOf(view.type));
        return false;
    }

    // 行距不符 = 按错误步长铺满行区（它会静默写坏相邻内容行，画面只是「颜色不对」）。
    // 这是「文件里的块」与「池里的行」之间唯一的口径检查点 ⇒ 在这里 fail-fast。
    if (view.row_bytes != pool->GetRowBytes())
    {
        MLogErrorF(SceneModule,"[GlobalSSBOBufferRegistry] UploadMaterialDataBlock 行距不符：type={} 块={} 池={}",
                  hgl::serialize::EnumNameOf(view.type), view.row_bytes, pool->GetRowBytes());
        return false;
    }

    GlobalSSBORowRangeLease lease = AcquireRowRangeLease(view.type, view.row_count);
    if (!lease)
        return false;

    if (!WriteRowRange(view.type, lease.GetFirstRow(),
                       static_cast<const void *>(view.rows), view.row_count))
    {
        // 写失败 ⇒ 区间已经没用了，别把半截数据留在池里。
        lease.Release();
        return false;
    }

    out_lease = std::move(lease);

    if (ULRE_DEBUG_ON(Upload))
        MLogInfoF(SceneModule,"[GlobalSSBOBufferRegistry] MaterialDataBlock 上传 type={} rows={} first_row={} row_bytes={}",
                 hgl::serialize::EnumNameOf(view.type), view.row_count, out_lease.GetFirstRow(), view.row_bytes);

    return true;
}

const ::hgl::mtl::MeshDrawParams *GlobalSSBOBufferRegistry::GetMeshDrawParamsRow(const uint32_t geometry_id) const
{
    // B4-ii：三个专用读口=泛型口薄包装（行 0 是「无」哨兵 ⇒ 专用口显式挡掉，泛型口只挡越界）
    return geometry_id == 0
        ? nullptr
        : GetTypedRow<::hgl::mtl::MeshDrawParams>(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id);
}

const ::hgl::mtl::GeometryAABB *GlobalSSBOBufferRegistry::GetGeometryAABB(const uint32_t id) const
{
    // GeometryAABB 池行 0 是「始终可见」负半径哨兵 ⇒ 不挡 0
    return GetTypedRow<::hgl::mtl::GeometryAABB>(::hgl::scene::GlobalSSBOType::GeometryAABB, id);
}

uint32_t GlobalSSBOBufferRegistry::GetPinnedRowCount() const
{
    uint32_t total = 0;
    for (uint32_t index = 0; index < ::hgl::scene::GlobalSSBOTypeCount; ++index)
    {
        const auto type = static_cast<::hgl::scene::GlobalSSBOType>(index);
        total += IsArenaRangePoolType(type)
            ? range_pools[index].GetPendingReleaseCount()
            : pools[index].GetPendingReleaseCount();
    }
    return total;
}

uint32_t GlobalSSBOBufferRegistry::CollectRetiredRowPools(const uint64_t completed_epoch,
                                                          const uint32_t max_rows)
{
    // UINT64_MAX 只代表「已证明静默」这一种证据 ⇒ 必须由退休闸门背书。
    // 未开闸时一律拒绝并记账（调用方的错，不是可以静默忽略的状态）。
    if (UINT64_MAX == completed_epoch)
    {
        if (!retire_gate.RetireAllowed("GlobalSSBOBufferRegistry::CollectRetiredRowPools"))
            return 0;
    }

    uint32_t total  = 0;
    uint32_t budget = max_rows;

    for (uint32_t index = 0; index < ::hgl::scene::GlobalSSBOTypeCount; ++index)
    {
        if (budget == 0u)
            break;                      //成本护栏：剩下的池留到下一帧

        const auto type = static_cast<::hgl::scene::GlobalSSBOType>(index);
        const uint32_t got = IsArenaRangePoolType(type)
            ? range_pools[index].CollectRecyclable(completed_epoch, &retire_gate, budget)
            : pools[index].CollectRecyclable(completed_epoch, nullptr, &retire_gate, budget);

        total  += got;
        budget -= (got < budget) ? got : budget;
    }

    return total;
}

} // namespace hgl::scene
