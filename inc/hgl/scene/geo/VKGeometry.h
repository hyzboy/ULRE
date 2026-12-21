#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/type/String.h>
#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/log/Log.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/scene/geo/MeshletGeometryData.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::render::vulkan { class Buffer; }

namespace hgl::scene{

// 本头直接使用 CMMath 的 BoundingVolumes / 矩阵类型；此前靠 ViewportInfo.h 的
// `using namespace hgl::math` 传递可见性（契约层移走后该路径不再成立）。
using namespace hgl::math;

// forward declare GeometryData to avoid including heavy headers
class GeometryData;

class GlobalSSBOBufferRegistry;

/**
 * GeometryState —— Geometry 与全局行池之间的**生命周期状态**（批次 R4 ①）。
 *
 * 为什么需要它：`~Geometry()` 过去在一条路径里把「MeshDrawParams 行 + 四段 Meshlet 池区间
 * + 六段 Cluster 池区间 + ID」一次性全部归还，因此**无法表达部分进度**。退休必须
 * 分步走（每一步都要拿 GPU 完成证据），所以需要一个能回答「现在有没有可退休的资源、
 * 归还进行到哪一段」的状态。
 *
 * 状态只能由下面的显式转换改变，任何写资源字段的路径都必须同步推进状态：
 *
 * | 状态 | 含义 | 池资源 |
 * |------|------|--------|
 * | `Unpublished` | 尚未注册，或注册中途失败已完整回滚 | 无（不得持有行号） |
 * | `Active` | `RegisterMeshDrawParams()` 成功返回：ID 已取、八段池区间已就位、**两条一号双表基行都已发布** | 全部持有 |
 * | `Closing` | 已被 `BeginRetire` 受理，资源仍在工作（退休记录持有） | 全部持有，逐步归还 |
 * | `Retired` | 退休记录已归还全部资源，可以销毁对象 | 无 |
 *
 * 注意 `Unpublished → Retired` 不是合法转换：从未发布的几何体由析构直接释放（无池资源），
 * 不需要退休记录，也不该被记成「已退休」。
 */
enum class GeometryState : uint8_t
{
    Unpublished   = 0,
    Active        = 1,
    Closing       = 2,
    Retired       = 3,
};

/// 状态名（写日志/报告用，永远返回静态字符串）。
const char *GeometryStateName(GeometryState state);

/**
 * 无效行号哨兵，与 `ActiveRowPool::InvalidRowID` 同值（`.cpp` 内有 static_assert 守护）。
 * 这里不 include 行池头：本头被大量渲染路径包含，保持轻量。
 */
constexpr uint32_t kGeometryRetireInvalidRow = 0xffffffffu;

/**
 * GeometryRetirePayload —— 一个 Geometry 在退休瞬间**持有的全部全局池资源**的快照（批次 R4 ②③）。
 *
 * 为什么要把字段搬出来：退休必须分步、可重试（每步都要 GPU 完成证据），而 `Geometry`
 * 本身随时可能被销毁。把「归还什么」从「对象还在不在」里解耦出来，退休记录就能在
 * `Geometry` 与句柄都看不见之后，仍然准确地继续归还剩下的段，且不会重复归还。
 *
 * 因此本结构是**纯 POD**（可放进 `hgl::ValueArray`，无字符串、无智能指针、无析构）：
 *
 * | 段 | 字段 | 归还方式 |
 * |----|------|---------|
 * | MeshDrawParams 行 | `geometry_id` | `ReleaseID(geometry_id)` |
 * | Meshlet 描述符 / 包围盒 | `meshlet_descriptor_offset` / `meshlet_bounds_offset` + `meshlet_count` | `ReleaseRowRange` |
 * | Meshlet 顶点 / 三角形 | `meshlet_vertex_offset` / `meshlet_triangle_offset` + 各自 count | `ReleaseRowRange` |
 * | Cluster 六段 | `cluster_*_offset` + 各自 count | `ReleaseRowRange` |
 *
 * 一号双表的**基行**（`ClusterGeometryBasePool[geometry_id]`）不单独占字段：它就是
 * `geometry_id` 那一行，退休时清零发布。基行清零失败时**不得**归还任何 range / ID
 * （见 `GeometryRetirement.h`），否则行号被复用后旧基行还会被读到。
 *
 * 无效 / 未占用的段用 `kGeometryRetireInvalidRow` + `count == 0` 表示，归还点据此跳过。
 */
struct GeometryRetirePayload
{
    uint32_t geometry_id              = 0;                            ///<MeshDrawParams 行号(0 = 未占用)

    uint32_t meshlet_descriptor_offset= kGeometryRetireInvalidRow;    ///<Meshlet 描述符段首行
    uint32_t meshlet_descriptor_count = 0;                            ///<= meshlet_count
    uint32_t meshlet_bounds_offset    = kGeometryRetireInvalidRow;    ///<Meshlet 包围盒段首行
    uint32_t meshlet_bounds_count     = 0;                            ///<= meshlet_count
    uint32_t meshlet_vertex_offset    = kGeometryRetireInvalidRow;    ///<Meshlet 顶点段首行
    uint32_t meshlet_vertex_count     = 0;
    uint32_t meshlet_triangle_offset  = kGeometryRetireInvalidRow;    ///<Meshlet 三角形段首行
    uint32_t meshlet_triangle_count   = 0;
    uint32_t meshlet_count            = 0;                            ///<Meshlet 总数(0 = 无 meshlet 段)

    uint32_t cluster_meta_offset      = kGeometryRetireInvalidRow;    ///<Cluster 元数据段首行
    uint32_t cluster_meta_count       = 0;
    uint32_t cluster_descriptor_offset= kGeometryRetireInvalidRow;    ///<Cluster 描述符段首行
    uint32_t cluster_descriptor_count = 0;
    uint32_t cluster_bounds_offset    = kGeometryRetireInvalidRow;    ///<Cluster 包围盒段首行
    uint32_t cluster_bounds_count     = 0;
    uint32_t cluster_group_offset     = kGeometryRetireInvalidRow;    ///<Cluster 分组段首行
    uint32_t cluster_group_count      = 0;
    uint32_t cluster_member_offset    = kGeometryRetireInvalidRow;    ///<Cluster 成员段首行
    uint32_t cluster_member_count     = 0;
    uint32_t cluster_leaf_id_offset   = kGeometryRetireInvalidRow;    ///<Cluster 叶 ID 段首行
    uint32_t cluster_leaf_count       = 0;
    uint32_t cluster_dgf_offset       = kGeometryRetireInvalidRow;    ///<DGF 128B 块段首行
    uint32_t cluster_dgf_count        = 0;
    uint32_t cluster_count            = 0;                            ///<Cluster 总数(0 = 无 cluster 段)

    /// 是否还持有任何全局池资源（基行/ID/range）。返回 false ⇒ 退休记录只剩「销毁对象」一步。
    ///
    /// 口径：**任一 count != 0 就算持有**，包括 meshlet 的四段子计数。meshlet 段本身由
    /// `VKGeometry.cpp` 的 `if (!meshlet_data.descriptors.IsEmpty())` 守卫写入，且
    /// `meshlet_descriptor_count = meshlet_bounds_count = meshlet_count`（同批赋值），
    /// 所以今天 `vertex/triangle_count != 0 ⇒ meshlet_count != 0` 恒成立、四段子计数是冗余的。
    /// 但这条不变量跨函数、没有任何断言保护；把子计数纳入判定后，即使它哪天被破坏，
    /// 判据也只是**偏保守**（多走一次归还/pin），不会把还在被 GPU 读的行号当成已释放。
    /// 只看计数、不看 offset：offset 非 0 而计数为 0 ⇒ 一段行都没拿过，归还 0 行是无意义动作。
    bool    HasPoolResources()const
    {
        return geometry_id != 0 ||
               meshlet_count != 0 ||
               meshlet_descriptor_count != 0 ||
               meshlet_bounds_count != 0 ||
               meshlet_vertex_count != 0 ||
               meshlet_triangle_count != 0 ||
               cluster_count != 0 ||
               cluster_meta_count != 0 ||
               cluster_descriptor_count != 0 ||
               cluster_bounds_count != 0 ||
               cluster_group_count != 0 ||
               cluster_member_count != 0 ||
               cluster_leaf_count != 0 ||
               cluster_dgf_count != 0;
    }
};//GeometryRetirePayload

/**
 * @brief `~Geometry()` 对「手上还攥着的池资源」该采取哪种处置（批次 R4-d）。
 *
 * 析构是**唯一**没有走退休泵的归还入口，而它恰恰最危险：调用点只知道「对象没人指了」，
 * 完全不知道 GPU 是否还在读这些行号。历史做法（R4-pre-b 之前）是无条件 `ReleaseRowRange`
 * / `ReleaseID`，运行时（闸门开着）行号立刻进可分配集 ⇒ 下一帧可能被别的几何体复用
 * ⇒ 脏行号被读 = 画面随机破碎。这正是 F1（拿帧号当 GPU 完成凭据）的另一面：
 * **没有凭据就不能归还**。
 *
 * 本枚举把判据拆成纯函数（`Geometry::ResolveDestructorDisposition()`，无副作用、可单测），
 * 处置口径与 §5.4 一致：
 *
 * | 值 | 触发条件 | 处置 |
 * |----|---------|------|
 * | `NothingToRelease` | 没有池指针（从未注册，或已 `DetachRetirePayload` 移交） | 什么都不做 |
 * | `ReleasedUnpublished` | `Unpublished`：从没发布过，GPU 不可能见过这些行 | 正常归还（现状不变） |
 * | `ReleasedSilent` | `Active`/`Closing` 且注册表已「关准入 + 开退休闸」= 关闭流程在**已证明设备静默**的点上 | 正常归还（现状不变） |
 * | `RefusedLivePinned` | `Active`/`Closing` 且闸门未开 ⇒ 拿不到任何静默凭据 | **报错 + 转 pin**（`ReleaseDeferred`，行号保持占用，由 `CollectRetiredRowPools(UINT64_MAX)` 在证明静默后统一回收），绝不立即归还 |
 * | `SkippedRetired` | `Retired` 却仍有残留字段（不变量被破坏） | 报错 + 跳过归还（泵已归还过一次，重复归还 = 双重复用） |
 * | `RefusedStaleGeneration` | `owner_generation` ≠ 注册表当前代 ⇒ 期间发生过 `Release()`/重建，行号已换主人 | 报错 + **完全不碰池**（旧行号可能已属于别的几何体） |
 *
 * 注意判定顺序：代校验**先于**状态判定 —— 代不对时状态本身也是上一代留下的，毫无意义。
 */
enum class GeometryDtorDisposition : uint8_t
{
    NothingToRelease      = 0,   ///<无池指针：从没注册过，或资源已移交退休记录
    ReleasedUnpublished   = 1,   ///<未发布过 ⇒ 正常归还
    ReleasedSilent        = 2,   ///<闸门已开（证明静默）⇒ 正常归还
    RefusedLivePinned     = 3,   ///<仍在生命周期内且无静默凭据 ⇒ 报错 + 转 pin
    SkippedRetired        = 4,   ///<已退休仍有残留（不变量破坏）⇒ 报错 + 跳过
    RefusedStaleGeneration= 5,   ///<注册表代不匹配 ⇒ 报错 + 完全不碰池
};

/**
 * 几何体数据访问接口<br>
 * Geometry的存为是为了屏蔽GeometryData的初始化之类的访问接口，以便于更好的管理和使用
 */
class Geometry
{
    OBJECT_LOGGER

protected:

    AnsiString      geometry_name;

    GeometryData *  geometry_data;

protected:

    BoundingVolumes bounding_volumes;    ///<包围体

    /// 可选 CPU 蒙皮输入流（.geometry 的 skin_joints / skin_weights），仅蒙皮几何持有。
    ::hgl::render::vulkan::Buffer *skin_joints_buffer = nullptr;
    ::hgl::render::vulkan::Buffer *skin_weights_buffer = nullptr;

protected:

    /**
     * @brief 构造/析构**只对 `GeometryFactory` 开放**。
     *
     * 业务层不得 `new Geometry` / `delete Geometry`：创建统一走
     * `GeometryFactory::Create`，销毁统一走 `GeometryFactory::Destroy`
     * （且只有未发布回滚或已完成退休/静默关闭才允许）。派生测试替身可以
     * 直接调用受保护构造，这是唯一保留的派生入口。
     */
    friend class GeometryFactory;

    Geometry(const AnsiString &pn,GeometryData *pd);
    virtual ~Geometry();

public:

          void             SetBoundingVolumes(const BoundingVolumes &bv)
          {
              bounding_volumes=bv;

              // 一号双表：AABB 行的来源就是本包围体 ⇒ 来源一变必须刷新行。
              // （实测坑：GeometryCreater::CreateWithAABB 是"先 Create() 后 SetBoundingVolumes"，
              //   只在创建期写一次会让 AABB 行永远停在"未设"状态 —— 即始终可见哨兵。）
              RefreshGeometryAABBRow();
          }

    const BoundingVolumes &GetBoundingVolumes()const{return bounding_volumes;}

    void SetSkinBuffers(::hgl::render::vulkan::Buffer *joints, ::hgl::render::vulkan::Buffer *weights)
    {
        skin_joints_buffer = joints;
        skin_weights_buffer = weights;
    }
    ::hgl::render::vulkan::Buffer *GetSkinJointsBuffer() const { return skin_joints_buffer; }
    ::hgl::render::vulkan::Buffer *GetSkinWeightsBuffer() const { return skin_weights_buffer; }
    bool HasSkinBuffers() const { return skin_joints_buffer != nullptr && skin_weights_buffer != nullptr; }

public:

    const   AnsiString &    GetName         ()const{ return geometry_name; }

    const   bool            IsValid         ()const{ return geometry_data!=nullptr; }///<是否有效

            virtual
            const   VkDeviceSize    GetVertexCount  ()const;

            const   uint32_t        GetVertexAttribBufferCount     ()const;
            const   int             GetVertexAttribBufferIndex     (const ::hgl::render::VertexSemantic semantic)const;

            ::hgl::render::vulkan::VertexAttribBuffer *           GetVertexAttribBuffer          (const int)const;
            ::hgl::render::vulkan::VertexAttribBuffer *           GetVertexAttribBuffer          (const ::hgl::render::VertexSemantic semantic)const;
            VkBuffer        GetVkBuffer     (const int index)const;
            VkBuffer        GetVkBuffer     (const ::hgl::render::VertexSemantic semantic)const;

    const   int32_t         GetVertexOffset ()const;                        ///<取得顶点偏移(注意是顶点不是字节)

    const uint32_t        GetIndexCount   ()const;
            ::hgl::render::vulkan::IndexBuffer *   GetIBO          ()const;
            BufferHandle    GetIBOHandle    ()const;                          ///<托管句柄（无托管身份 ⇒ 无效）
    const   uint32_t        GetFirstIndex   ()const;                        ///<取得第一个索引
    const   GeometryVertexFormat &GetGeometryVertexFormat()const;

    GeometryBufferPool *     GetGeometryBufferPool          ()const;                        ///<取得顶点数据管理器

protected:

    uint32_t            geometry_id = 0;
    GlobalSSBOBufferRegistry *mesh_draw_params_pool = nullptr;

    /// 生命周期状态（见 GeometryState 注释）。只由 MarkGeometryActive / BeginGeometryClosing /
    /// MarkGeometryRetired 改变，读状态不得触碰池（保证「退休后仍可安全查询」）。
    GeometryState   geometry_state = GeometryState::Unpublished;

    /// 注册时记录的行池**所属注册表代**：用于退休分步泵与析构的防悬空校验（R4-d）。
    /// 只增不减 ⇒ 与注册表当前代不一致即说明期间发生过 Release()/重建，禁止再按旧偏移归还。
    uint64_t        owner_generation = 0;
    MeshletGeometryData meshlet_data;
    uint32_t meshlet_descriptor_offset = 0;
    uint32_t meshlet_bounds_offset = 0;
    uint32_t meshlet_vertex_offset = 0;
    uint32_t meshlet_triangle_offset = 0;
    uint32_t meshlet_count = 0;
    uint32_t meshlet_vertex_count = 0;
    uint32_t meshlet_triangle_count = 0;

    // 阶段 C1：Cluster DAG 全量表的池区间。行号 = 稳定 cluster / group ID（不是发布行号），
    // 因此 C2/C3 的 cut 可以按 ID 直接寻址；全 0 = 无 DAG 或未上传。
    uint32_t cluster_meta_offset = 0;
    uint32_t cluster_descriptor_offset = 0;
    uint32_t cluster_bounds_offset = 0;
    uint32_t cluster_group_offset = 0;
    uint32_t cluster_member_offset = 0;
    uint32_t cluster_leaf_id_offset = 0;
    uint32_t cluster_count = 0;
    uint32_t cluster_group_count = 0;
    uint32_t cluster_member_count = 0;
    uint32_t cluster_leaf_count = 0;
    uint32_t cluster_dgf_block_offset = 0;
    uint32_t cluster_dgf_block_count = 0;

    /// C1 上传：把 clusters 的六张全量表写进池并自证（失败自动回滚，可重试）。
    /// mesh_vertex_base / mesh_triangle_base = 本次已申请的 Meshlet 顶点/三角形池基址。
    bool UploadClusterTables(GlobalSSBOBufferRegistry *pool,
                             uint32_t mesh_vertex_base, uint32_t mesh_vertex_count,
                             uint32_t mesh_triangle_base, uint32_t mesh_triangle_count);
    void ReleaseClusterTables(GlobalSSBOBufferRegistry *pool);

    /// 注册失败的统一回滚（R4-a）：把 RegisterMeshDrawParams 本次已拿到的 cluster 表、
    /// Meshlet 四段和 geometry_id 全部归还，状态回到 Unpublished。
    /// 只在「本次调用新 acquiring 了 geometry_id」时使用：已发布几何体的重注册失败
    /// 必须保留原有行号（否则会把一个仍在被实例引用的几何体打成空引用）。
    /// 闸门关闭期间这些归还调用会转成 pin，行号不会立刻复用（R4-pre-b 语义）。
    void RollbackMeshDrawParamsRegistration(GlobalSSBOBufferRegistry *pool);

    /// 立即归还本对象攥着的**全部**池行（`ReleasedUnpublished` / `ReleasedSilent` 两条处置用）。
    /// 内容与 R4-d 之前的析构体逐字等价（同顺序、同接口、同字段清零），只是搬进函数，
    /// 好让析构按处置分派：基行刷新（`ReleaseClusterTables` 末段）只在「真的归还了」时做。
    void ReleasePoolRowsNow();

    /**
     * @brief 拿不到静默凭据时的安全处置（R4-d，`RefusedLivePinned` 用）：把每一行**转为 pin**
     *        （`ActiveRowPool::ReleaseDeferred(id, UINT64_MAX, gate)`）而不是归还。
     *
     * 效果：行号继续保持 Active、绝不进入可分配集，直到关闭流程在已证明设备静默的点上
     * `CollectRetiredRowPools(UINT64_MAX)` 统一回收（owner 域 = 同一个闸门地址，与
     * `ActiveRowPool::Release` 的闸门 pin 完全同轨）。因此「析构绕过退休泵」最坏只损失
     * 一段行号容量，不会损失正确性。
     *
     * 刻意**不**调用 `RefreshClusterGeometryBaseRow()`：写基行 = 认定这些行号还归本几何体所有，
     * 而本处置的前提恰恰是「无法证明」。行内容保持原样，被 pin 住也就没人能拿到。
     *
     * @param reason 计入闸门退休拒绝记账的调用点名（出现在关闭报告里）
     * @return 全部行都已进入 pin 状态才算 true；任何一行受理失败 ⇒ false（调用方补报错）
     */
    bool PinPoolRowsUntilProven(const char *reason);

public:

    /// 刷新 GeometryAABB 行（一号双表的 AABB 行**唯一写入口**）：从当前包围体生成 AABB 行。
    /// 无效包围体 ⇒ 写「始终可见」哨兵（radius < 0）；无池/无行号时静默跳过（尚未注册）。
    void                RefreshGeometryAABBRow();

    /// Cluster 基址行写入口（C3-W5，**第二个一号双表**）：把本几何六段池偏移/计数写进
    /// ClusterGeometryBasePool 的 geometry_id 行，供「工作项生成内核」填 ClusterWorkItem 基址段。
    /// 同样是清空入口：ReleaseClusterTables 之后重刷 ⇒ 无 DAG 几何恒为全 0 行，
    /// 不会留下指向已释放池段的脏基址。仅在已注册池且 geometry_id != 0 时写。
    bool                RefreshClusterGeometryBaseRow();

    uint32_t            GetGeometryID() const { return geometry_id; }

    /// S2：跨帧缓存 / GPU 间接命令**必须**用这个入口取 MeshDrawParams 行号。
    /// 与 `GetGeometryID()` 的唯一差别：`Unpublished` 一律返回 0。
    /// 依据（I1 发布纪律）：`RegisterMeshDrawParams()` 里 `MarkGeometryActive()` 是最后一个成功步骤，
    /// 每条中途失败路径都会把本轮新申请的 `geometry_id` 抹回 0 再归还行号，
    /// 所以「非 0」等价于「已发布过」；把这条纪律做成结构性保证，就不再有
    /// 「拿到行号但生成内核/回读永远看不见该行」的中间态可被缓存下来。
    /// `Closing` / `Retired` 不需要额外分支：`DetachRetirePayload()` 这个所有权分界点
    /// 已经把 `geometry_id` 清 0（见该函数「交空本对象」段），退休后的行号本就不存在。
    /// 此时本入口返回 0 ⇒ 消费者按「未就绪」降级；若它因此重试 `EnsureMeshDrawParams()`，
    /// `RegisterMeshDrawParams()` 的 `IsRetiring()` 前置检查会拒绝重注册，不会分配新行，
    /// 因而不会与退休记录争抢同一段区间。
    /// 仅在本对象内读 `geometry_id` 的路径（AABB / Cluster 基址刷新、析构归还、退休快照）
    /// 继续用原入口 `GetGeometryID()`。
    uint32_t            GetPublishedGeometryID() const
    {
        return GeometryState::Unpublished == geometry_state ? 0u : geometry_id;
    }

    uint32_t            GetMeshletOffset() const { return cluster_descriptor_offset; }
    uint32_t            GetMeshletCount() const { return cluster_leaf_count != 0 ? cluster_leaf_count : meshlet_count; }
    bool                SetMeshletData(const MeshletGeometryData &data);

    /// Geometry v2 的 Cluster DAG 是否已随几何体载入（阶段 B 仅驻留 CPU，不参与绘制）。
    bool                HasClusterDag() const { return meshlet_data.HasClusterDag(); }
    /// DAG 全量数据；上传后依然存在（上传只回收四个池数组）。
    const ClusterGeometryData &GetClusterData() const { return meshlet_data.clusters; }

    /// C1：全量表已上传到 GPU（行号 = 稳定 cluster ID）。
    bool                HasClusterGpuTables() const { return cluster_count != 0; }
    uint32_t            GetClusterDescriptorOffset() const { return cluster_descriptor_offset; }
    uint32_t            GetClusterBoundsOffset() const { return cluster_bounds_offset; }
    // C3-3：cut/NF/闭包按**池内绝对行号**寻址，四个基址必须对外可读（见 contract §4.2f）。
    // 未上传（无 DAG）时全为 0，与 HasClusterGpuTables()==false 同判。
    uint32_t            GetClusterMetaOffset() const { return cluster_meta_offset; }
    uint32_t            GetClusterGroupOffset() const { return cluster_group_offset; }
    uint32_t            GetClusterMemberOffset() const { return cluster_member_offset; }
    uint32_t            GetClusterMemberCount() const { return cluster_member_count; }
    uint32_t            GetClusterLeafIdOffset() const { return cluster_leaf_id_offset; }
    uint32_t            GetClusterCount() const { return cluster_count; }
    uint32_t            GetClusterGroupCount() const { return cluster_group_count; }
    uint32_t            GetClusterLeafCount() const { return cluster_leaf_count; }
    uint32_t            GetClusterDgfBlockOffset() const { return cluster_dgf_block_offset; }
    uint32_t            GetClusterDgfBlockCount() const { return cluster_dgf_block_count; }
    const GlobalSSBOBufferRegistry *GetMeshDrawParamsRegistry() const { return mesh_draw_params_pool; }

    /// 非 const 版：退休路径要真的调用归还接口（`ReleaseRowRange` / `Write` 都不是 const）。
    GlobalSSBOBufferRegistry    *GetMeshDrawParamsRegistry() { return mesh_draw_params_pool; }

    // ---- 生命周期状态（R4 ①；全部为纯 CPU 查询/转换，不触碰任何池资源）----

    GeometryState   GetGeometryState() const { return geometry_state; }
    uint64_t        GetOwnerGeneration() const { return owner_generation; }

    /// 当前状态是否「持有可退休的池资源」（只有 Active 才有）。
    /// 注意 `BeginRetire` 的受理范围更宽：`Unpublished` 的几何体可能仍留有已申请的 range
    /// （注册中途回滚失败），那些段也必须由退休记录归还，所以受理点按 `IsRetiring()` 防重复。
    bool            CanBeginRetire() const { return GeometryState::Active == geometry_state; }

    /// 是否已进入退休流程（Active 之后的状态）；退休记录与泵用它判断「别重复受理」。
    bool            IsRetiring() const
    {
        return GeometryState::Closing == geometry_state || GeometryState::Retired == geometry_state;
    }

    /// Unpublished → Active。只在 `RegisterMeshDrawParams()` 的成功出口调用；
    /// 已是 Active ⇒ 返回 true（重注册刷新内容，状态不变）；其余状态 ⇒ 记账并拒绝。
    bool            MarkGeometryActive();

    /// Active → Closing。`BeginRetire` 受理时调用；非 Active ⇒ 拒绝（返回 false）。
    bool            BeginGeometryClosing();

    /// Closing → Retired。退休记录确认全部资源已归还后调用；非 Closing ⇒ 拒绝并报错。
    bool            MarkGeometryRetired();

    /**
     * @brief 析构处置决策（R4-d，**纯查询**：不碰池、不改状态、不打日志）。
     *
     * 拆成纯函数的原因：析构里没法断言，而这条判据是整个批次里唯一「一旦判错就静默损坏画面」
     * 的分支。单测（TestGeometryRetirement T17）直接对返回值逐一断言。
     */
    GeometryDtorDisposition ResolveDestructorDisposition() const;

    /// 是否仍攥着任何池资源（与 `GeometryRetirePayload::HasPoolResources()` 同一口径）。
    /// `Retired` 之后应为 false；为 true 即不变量被破坏。
    bool            HasPoolResourceResidue() const;

    /**
     * @brief 把本几何体持有的全部全局池资源**移交**给退休载荷（批次 R4 ②③）。
     *
     * 一次调用同时做三件事：拷贝快照到 `out`、（`Active` 时）进入 `Closing`、清空本对象的
     * 池字段（`geometry_id` / `mesh_draw_params_pool` / 十段 offset 归零、count 归零）。
     * 于是「谁负责归还」只有一个答案：调用返回之后**只有退休记录**能归还这些资源，
     * `~Geometry()` 看到的是空字段，自然不会重复归还（重复归还会让行号被双重复用）。
     *
     * 返回值只表示「是否从 `Active` 正常进入退休」；`Unpublished` 返回 false 但**仍然快照并
     * 交空**，因为注册中途回滚的几何体可能仍留有 range —— 这些也必须由记录来归还。
     * `Closing` / `Retired` ⇒ 已移交过，`out` 保持空且不做任何改动（返回 false）。
     * CPU 侧 `geometry_data` 不受影响，仍由本对象拥有并在退休末段随对象一起销毁。
     */
    bool            DetachRetirePayload(GeometryRetirePayload &out);

    /// 移交后清零一号双表基行：`ClusterGeometryBasePool[geometry_id]` 写全零行。
    /// 与 `RefreshClusterGeometryBaseRow()` 同一张表、同一发布口径，但读的是退休载荷里的
    /// 行号（本对象字段已清空），供退休泵在归还任何 range / ID **之前**先清基行。
    /// 只做清零发布，不归还资源；pool 为空或 id==0 视为「无需清零」返回 true；失败 ⇒ false。
    static bool     ClearRetiredClusterBaseRow(GlobalSSBOBufferRegistry *pool, uint32_t geometry_id);

    void                SetGeometryID(uint32_t id) { geometry_id = id; }

    /**
     * 动态绘制所有者专用：只归还 MeshDrawParams（及其同号 AABB）行并交出行所有权。
     * 仅接受 Active 且无 Meshlet/Cluster 区间的几何。ready_epoch 有限时行进入
     * 有界退休队列，证明完成水位越过阈值前内容保留、行号不重用；UINT64_MAX 为
     * pin 至关闭静默点。成功后对象转 Retired，析构不再重复归还或报绕过退休泵。
     */
    bool                RetireDynamicDrawRow(uint64_t ready_epoch);

    bool                RegisterMeshDrawParams(GlobalSSBOBufferRegistry *pool, ::hgl::render::vulkan::Device *dev);
    bool                EnsureMeshDrawParams(GlobalSSBOBufferRegistry *pool, ::hgl::render::vulkan::Device *dev)
    {
        if (geometry_id != 0)
            return true;
        return RegisterMeshDrawParams(pool, dev);
    }

};//class Geometry
}//namespace hgl::scene
