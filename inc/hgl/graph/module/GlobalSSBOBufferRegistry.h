#pragma once

#include <hgl/log/Log.h>
#include <hgl/graph/module/GraphModule.h>
#include <hgl/graph/ssbo/GlobalSSBOTypes.h>
#include <hgl/graph/ssbo/MaterialSSBOLayout.h>
#include <hgl/graph/ShaderBufferSources.h>
#include <hgl/graph/ubo/GlobalAddresses.h>
#include <hgl/mtl/MaterialDataBlock.h>
#include <hgl/vk/buffer/ActiveRowPool.h>
#include <hgl/vk/buffer/ActiveRowLease.h>
#include <hgl/vk/buffer/StructView.h>

#include <hgl/graph/CameraInfo.h>
#include <hgl/common/RenderOptions.h>

namespace hgl::graph
{

class DeviceBuffer;
class IGPUBuffer;
class GlobalSSBOBufferRegistry;
class GlobalSSBORowRangeLease;

/**
 * GlobalSSBODataAccessor —— 全局 SSBO 行的 RAII 访问器。
 *
 * = 通用行租约 ActiveRowLease（关联池 + 申请行号 + 析构自动归还）
 *   + 全局类型与 SSBO 标识（GlobalSSBOType / ssbo_id）。
 *
 * 既支持材质字段（PBRSurface / EmissiveSurface / TransmissionSurface），
 * 也支持几何绘制参数（MeshDrawParams）。
 */
class GlobalSSBODataAccessor : public ActiveRowLease
{
    GlobalSSBOType global_ssbo_type = GlobalSSBOType::MeshDrawParams;
    uint32_t ssbo_id = 0;

    GlobalSSBODataAccessor(
        ActiveRowPool *pool,
        const GlobalSSBOType in_type,
        const uint32_t in_ssbo_id)
        : ActiveRowLease(pool)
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
    GlobalSSBOType GetGlobalSSBOType() const { return global_ssbo_type; }

    GlobalSSBOBinding GetGlobalSSBOBinding() const
    {
        return {global_ssbo_type, ssbo_id, GetRowID()};
    }
};

struct GlobalRowBufferInfo
{
    GlobalSSBOType global_ssbo_type = GlobalSSBOType::PBRSurface;
    void *cpu_base = nullptr;
    uint64_t gpu_base = 0;
    uint32_t row_bytes = 0;
    uint32_t row_capacity = 0;
    DeviceBuffer *buffer = nullptr;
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
 */
GRAPH_MODULE_CLASS(GlobalSSBOBufferRegistry)
{
private:
    ActiveRowPool pools[GlobalSSBOTypeCount];
    DeviceBuffer *global_addresses_table_buffer = nullptr;
    StructView<GlobalAddresses> *global_addresses_table = nullptr;
    uint64_t      global_addresses_addr = 0;      ///< 表**第 0 槽**基址；第 n 槽 = 基址 + n*槽步长
    bool initialized = false;

    /// P4 诊断快照注册 id（DebugBridge 关闭时恒为 0）。设备级全局资源 ⇒ owner_world=0。
    /// Release 时**先注销再释放缓冲**，避免能力表/快照持有悬空 buffer 指针；注册/注销
    /// 均在渲染线程（见 DebugCaptureQueue 生命周期契约）。
    uint64_t pool_capture_ids[GlobalSSBOTypeCount]{};
    uint64_t global_addresses_capture_id = 0;

    /// CPU 侧镜像：全局字段（所有帧槽相同）+ 每帧槽字段（sky / viewport / shadow 地址）。
    /// 写表时按槽组合 —— 表本体只有一份，槽靠「基址 + 槽号*槽步长」切分。
    GlobalAddresses global_addresses_global{};

    struct GlobalAddressesSlot
    {
        uint64_t viewport = 0;
    };
    GlobalAddressesSlot global_addresses_slots[kGlobalAddressesSlotCount];

    GlobalSSBOBufferRegistry(GraphicsContext *);
    ~GlobalSSBOBufferRegistry() = default;

    friend class GraphModuleManager;

    void OnGraphicsContextChanged(GraphicsContext *) override;
    bool InitializePools();
    bool CreatePool(const GlobalSSBOConfig &config);
    bool InitializeGlobalAddressesTable();

public:
    void Release() override;

    bool IsInitialized() const { return initialized; }

    ActiveRowPool *GetPool(GlobalSSBOType type)
    {
        if (!IsGlobalSSBOType(type))
            return nullptr;
        return &pools[static_cast<uint32_t>(type)];
    }

    const ActiveRowPool *GetPool(GlobalSSBOType type) const
    {
        if (!IsGlobalSSBOType(type))
            return nullptr;
        return &pools[static_cast<uint32_t>(type)];
    }

    uint64_t GetGPUBase(GlobalSSBOType type) const
    {
        const auto *pool = GetPool(type);
        return pool ? pool->GetGPUBase() : 0;
    }

    /// 本帧槽的表地址（pc_root.addr_global_addresses 的取址来源；未初始化时为 0）。
    /// 槽号取模 —— 调用方直接送 Context::Runner().GetFrameIndex() 或 CameraRow % 槽总数。
    uint64_t GetGlobalAddressesAddress(uint32_t frame_slot) const;

    /// 按「全局字段 + 该槽的 viewport 地址」组合并写入某帧槽（无变化则跳过）。
    /// 注：sky / shadow 已按 C2 随世界（写 `WorldAddresses`）⇒ 不再是本表的字段。
    bool CommitSlot(uint32_t frame_slot);
    bool CommitAllSlots();

    /// viewport 是单份 buffer（内容按 pass/RT 覆盖写、地址恒定）⇒ 一个地址写满所有帧槽。
    void SetViewportAddress(uint64_t addr);

    /// 调色板地址（BDA）：内容长期有效，地址只在 buffer 重建时才变（当前实现不重建）。
    void UpdateColorPaletteAddress(uint64_t addr_color_palette);

    uint32_t Acquire(GlobalSSBOType type)
    {
        auto *pool = GetPool(type);
        return pool ? pool->Acquire() : ActiveRowPool::InvalidRowID;
    }

    bool ReleaseID(GlobalSSBOType type, uint32_t id)
    {
        auto *pool = GetPool(type);
        return pool ? pool->Release(id) : false;
    }

    bool Write(GlobalSSBOType type, uint32_t id, const void *data, uint32_t bytes)
    {
        auto *pool = GetPool(type);
        if (!pool || !data || bytes == 0)
            return false;
        void *dst = pool->RowCPU(id);
        if (!dst || bytes > pool->GetRowBytes())
            return false;
        memcpy(dst, data, bytes);
        return pool->CommitRow(id);
    }

    template<typename T>
    bool Write(GlobalSSBOType type, uint32_t id, const T &val)
    {
        return Write(type, id, &val, sizeof(T));
    }

    bool IsActive(GlobalSSBOType type, uint32_t id) const
    {
        const auto *pool = GetPool(type);
        return pool ? pool->IsActive(id) : false;
    }

    // ---- 连续行区间（批量数据块专用）----
    //
    // 单行接口（Acquire/Write）刻意保持不动；批量走下面这组：一次拿一整段**连续**
    // 行号，块内第 i 行 ⇒ 池行号 `first + i`（调用方不需要持有行号表）。

    /// 申请 count 行连续区间，返回首行号；失败返回 InvalidRowID（全有或全无）。
    uint32_t AcquireRowRange(GlobalSSBOType type, uint32_t count)
    {
        auto *pool = GetPool(type);
        return pool ? pool->AcquireRun(count) : ActiveRowPool::InvalidRowID;
    }

    /// 归还连续区间。
    bool ReleaseRowRange(GlobalSSBOType type, uint32_t first, uint32_t count)
    {
        auto *pool = GetPool(type);
        return pool ? pool->ReleaseRun(first, count) : false;
    }

    /// 把 count 行原始字节写入区间起点，并整段标脏（一次 MarkDirty，不是 count 次）。
    bool WriteRowRange(GlobalSSBOType type, uint32_t first, const void *data, uint32_t count)
    {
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
    bool WriteRowRange(GlobalSSBOType type, uint32_t first, const T *rows, uint32_t count)
    {
        // 块视图的行指针是 `const uint8 *`。若让它悄悄绑到这个模板，T 会被推成 uint8，
        // 而行距检查必然失败 —— 那是运行期才能发现的蠢错，这里直接变成编译期错误。
        static_assert(sizeof(T) > 1,
                      "按行批量写不支持 1 字节行宽；整块字节写请显式转成 const void *");

        const auto *pool = GetPool(type);
        if (!pool || !rows || count == 0)
            return false;

        if (pool->GetRowBytes() != sizeof(T))
        {
            GLogError("[GlobalSSBOBufferRegistry] WriteRowRange row-size mismatch: type=%s expected=%zu actual=%u",
                      hgl::serialize::EnumNameOf(type), sizeof(T), pool->GetRowBytes());
            return false;
        }

        return WriteRowRange(type, first, static_cast<const void *>(rows), count);
    }

    /// RAII 版本：拿到即占用，离开作用域整段归还。
    GlobalSSBORowRangeLease AcquireRowRangeLease(GlobalSSBOType type, uint32_t count);

    /**
     * @brief 把一个物理数据块整块上传：申请区间 → 校验行宽 → 整段拷贝 → 整段标脏。
     *
     * 「文件里的数据块」和「池里的行」之间唯一的口径检查点：块的 `type` 决定进哪个池，
     * 块的 `row_bytes` 必须等于池行宽。任何一项不符都不写，避免按错误行距铺满整池。
     */
    bool UploadMaterialDataBlock(const mtl::MaterialDataBlockView &view,
                                 GlobalSSBORowRangeLease &out_lease);

    DeviceBuffer *GetBuffer(GlobalSSBOType type) const
    {
        const auto *pool = GetPool(type);
        return pool ? pool->GetBuffer() : nullptr;
    }

    uint32_t GetCapacity(GlobalSSBOType type) const
    {
        const auto *pool = GetPool(type);
        return pool ? pool->GetRowCapacity() : 0;
    }

    uint32_t GetActiveCount(GlobalSSBOType type) const
    {
        const auto *pool = GetPool(type);
        return pool ? pool->GetActiveCount() : 0;
    }

    GlobalSSBODataAccessor GetAccessor(GlobalSSBOType type)
    {
        auto *pool = GetPool(type);
        if (!initialized || !pool || !pool->IsReady() || pool->GetSSBOId() == 0)
        {
            // 三条件逐项打出：否则「未就绪」只能靠猜（initialized / 池就绪 / SSBO id）
            GLogError("[GlobalSSBOBufferRegistry] Accessor requested before ready: type=%s"
                      "（initialized=%d pool=%p IsReady=%d ssbo_id=%u）",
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
            GLogError(
                "[GlobalSSBOBufferRegistry] Material accessor row-size mismatch: type=%s expected=%u actual=%zu",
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
    bool WriteGeometryAABB(uint32_t id,const mtl::GeometryAABB &aabb);

    /// 读一行 GeometryAABB（CPU 侧；未初始化或越界返回 nullptr）
    /// 泛型类型化行读口：越界 / 池未建 / **行宽与 T 不符** ⇒ nullptr（不越界、不跨池强转）。
    /// 与既有三个专用读口同语义：**不做 IsActive 校验**（行池预分配；「未授权」由行 0 哨兵
    /// 与 `authored_flags` 表达，读取未激活行得到的是该行初值/残留，不会崩）。
    template<typename T>
    const T *GetTypedRow(GlobalSSBOType type, uint32_t row_id) const
    {
        const ActiveRowPool *pool = GetPool(type);

        if (!pool || row_id >= pool->GetRowCapacity() || pool->GetRowBytes() != sizeof(T))
            return nullptr;

        return static_cast<const T *>(pool->RowCPU(row_id));
    }

    const mtl::GeometryAABB *GetGeometryAABB(uint32_t id) const;

    /// 读一行 MeshDrawParams（CPU 侧，行号 = geometry_id）。
    /// B3-iii：CPU 侧组 ICB / 批聚簇键一律改读这一行（"CPU 也以这套数据跑"），
    /// 不再依赖每实体那份 `GeometryDataBuffer` / `GeometryDrawRange` CPU 副本。
    const mtl::MeshDrawParams *GetMeshDrawParamsRow(uint32_t geometry_id) const;

    // ---- MeshDrawParams 便捷接口（平滑过渡 GlobalSSBOBufferRegistry） ----

    uint32_t Acquire(const mtl::MeshDrawParams &params)
    {
        uint32_t id = Acquire(GlobalSSBOType::MeshDrawParams);
        if (id != ActiveRowPool::InvalidRowID)
            Write(GlobalSSBOType::MeshDrawParams, id, params);
        return id;
    }

    bool Write(uint32_t id, const mtl::MeshDrawParams &params)
    {
        return Write(GlobalSSBOType::MeshDrawParams, id, params);
    }

    bool ReleaseID(uint32_t id)
    {
        return ReleaseID(GlobalSSBOType::MeshDrawParams, id);
    }

    uint64_t GetMeshDrawParamsGPUBase() const
    {
        return GetGPUBase(GlobalSSBOType::MeshDrawParams);
    }

    uint64_t GetRowGPU(uint32_t id) const
    {
        const auto *pool = GetPool(GlobalSSBOType::MeshDrawParams);
        return pool ? pool->RowGPU(id) : 0;
    }

    DeviceBuffer *GetMeshDrawParamsBuffer() const
    {
        return GetBuffer(GlobalSSBOType::MeshDrawParams);
    }

    // 相机行**已下沉世界级**（`CameraInfoStorage`，16 槽 × HGL_FRAME_SLOT_TOTAL 帧槽，0 号槽=本世界默认相机）：
    // 本 registry 不再持有 `GlobalSSBOType::CameraInfo` 行池、全局相机号位图与 8 相机上限
    // （定稿见 doc/world-addresses-and-camera-model-plan.md §2；旧 API AcquireCamera / ReleaseCamera /
    //  CameraRow / WriteCameraRow / WriteCamera 已随之下线，改由 `CameraInfoStorage` 承担）。

    /// 全部行池的 CommitRow 被拒总次数。契约判据：正常运行恒为 0。
    /// 写入被静默拒绝 = 数据根本没到 GPU —— 这类故障不会让画面崩，只会让数据悄悄不对。
    uint64_t GetCommitRejectCount() const
    {
        uint64_t total = 0;

        for (uint32_t i = 0; i < GlobalSSBOTypeCount; ++i)
        {
            const auto *pool = GetPool(static_cast<GlobalSSBOType>(i));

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
 */
class GlobalSSBORowRangeLease
{
    GlobalSSBOBufferRegistry *registry = nullptr;
    GlobalSSBOType type = GlobalSSBOType::PBRSurface;
    uint32_t first = ActiveRowPool::InvalidRowID;
    uint32_t count = 0;

    GlobalSSBORowRangeLease(GlobalSSBOBufferRegistry *in_registry,
                            const GlobalSSBOType in_type,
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
        other.first = ActiveRowPool::InvalidRowID;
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
        return registry && first != ActiveRowPool::InvalidRowID && count != 0;
    }

    explicit operator bool() const { return IsValid(); }

    uint32_t GetFirstRow() const { return first; }
    uint32_t GetRowCount() const { return count; }
    uint32_t GetLastRow() const { return IsValid() ? first + count - 1 : ActiveRowPool::InvalidRowID; }

    GlobalSSBOType GetGlobalSSBOType() const { return type; }

    uint32_t GetSSBOId() const
    {
        const auto *pool = registry ? registry->GetPool(type) : nullptr;
        return pool ? pool->GetSSBOId() : 0;
    }

    /// 块内第 index 行的池行号（越界返回 InvalidRowID）。
    uint32_t RowIDAt(const uint32_t index) const
    {
        return (IsValid() && index < count) ? first + index : ActiveRowPool::InvalidRowID;
    }

    /// 块内第 index 行的全局绑定（供手工建实体路径直接赋给 MaterialRecipe）。
    /// 越界或租约失效返回默认构造的无效绑定。
    GlobalSSBOBinding GetGlobalSSBOBindingAt(const uint32_t index) const
    {
        const uint32_t row = RowIDAt(index);

        if (row == ActiveRowPool::InvalidRowID)
            return {};

        return {type, GetSSBOId(), row};
    }

    void Release()
    {
        if (registry && first != ActiveRowPool::InvalidRowID && count != 0)
            registry->ReleaseRowRange(type, first, count);

        registry = nullptr;
        first = ActiveRowPool::InvalidRowID;
        count = 0;
    }
};

inline GlobalSSBORowRangeLease GlobalSSBOBufferRegistry::AcquireRowRangeLease(const GlobalSSBOType type,
                                                                             const uint32_t count)
{
    const uint32_t first = AcquireRowRange(type, count);

    if (first == ActiveRowPool::InvalidRowID)
    {
        GLogError("[GlobalSSBOBufferRegistry] AcquireRowRangeLease failed: type=%s count=%u capacity=%u",
                  hgl::serialize::EnumNameOf(type), count, GetCapacity(type));
        return {};
    }

    return GlobalSSBORowRangeLease(this, type, first, count);
}


} // namespace hgl::graph
