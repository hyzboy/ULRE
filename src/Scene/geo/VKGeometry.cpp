#include<hgl/log/LogModules.h>
#include<hgl/scene/geo/VKGeometryData.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/debug/DebugChannel.h>
#include<hgl/scene/geo/ClusterUploadRows.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/VKShaderModule.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>

#ifdef _DEBUG
#include<hgl/render/vulkan/DeviceRuntimeState.h>

#include<hgl/mtl/MtlIncludes.h>


#endif//_DEBUG

namespace hgl::scene{

// 头里的哨兵必须与行池的 InvalidRowID 同值，否则退休记录的守卫会与 ~Geometry() 错位。
static_assert(kGeometryRetireInvalidRow == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID,
              "kGeometryRetireInvalidRow must match ActiveRowPool::InvalidRowID");

Geometry::Geometry(const AnsiString &pn,GeometryData *pd)
{
    geometry_name=pn;
    geometry_data=pd;

    LogVerbose(" Geometry: "+geometry_name);
}

const char *GeometryStateName(GeometryState state)
{
    switch (state)
    {
    case GeometryState::Unpublished:  return "Unpublished";
    case GeometryState::Active:       return "Active";
    case GeometryState::Closing:      return "Closing";
    case GeometryState::Retired:      return "Retired";
    default:                          return "Unknown";
    }
}

/* ── 生命周期状态转换（R4 ①）──────────────────────────────────────────────────
 * 三个转换都不读池、不写池，只改状态位：退休流程在「证明 GPU 不再引用」之前
 * 不能依赖任何池侧查询，否则就把状态机建在了自己正要证明的前提上。
 */

bool Geometry::MarkGeometryActive()
{
    if (GeometryState::Active == geometry_state)
        return true;            // 重注册刷新内容：状态已是 Active，不算转换

    if (GeometryState::Unpublished != geometry_state)
    {
        LogErrorF("[Geometry] 非法状态转换 {} → Active：{}（退休中的几何体不得重新发布）",
                 GeometryStateName(geometry_state), geometry_name.c_str());
        return false;
    }

    geometry_state = GeometryState::Active;
    return true;
}

bool Geometry::BeginGeometryClosing()
{
    if (GeometryState::Active != geometry_state)
    {
        LogErrorF("[Geometry] 非法状态转换 {} → Closing：{}（只有已发布的几何体可受理退休）",
                 GeometryStateName(geometry_state), geometry_name.c_str());
        return false;
    }

    geometry_state = GeometryState::Closing;
    return true;
}

bool Geometry::RetireDynamicDrawRow(uint64_t ready_epoch)
{
    if(GeometryState::Active != geometry_state || nullptr == mesh_draw_params_pool || 0 == geometry_id)
        return false;

    if(meshlet_count != 0 || meshlet_vertex_count != 0 || meshlet_triangle_count != 0
     || cluster_count != 0 || cluster_group_count != 0 || cluster_member_count != 0
     || cluster_leaf_count != 0 || cluster_dgf_block_count != 0)
        return false;

    GlobalSSBOBufferRegistry *pool = mesh_draw_params_pool;
    if(!pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id, ready_epoch))
        return false;

    geometry_id = 0;
    mesh_draw_params_pool = nullptr;
    owner_generation = 0;
    geometry_state = GeometryState::Retired;
    return true;
}

bool Geometry::MarkGeometryRetired()
{
    if (GeometryState::Retired == geometry_state)
        return true;            // 幂等：泵重试时不重复记账

    if (GeometryState::Closing != geometry_state)
    {
        LogErrorF("[Geometry] 非法状态转换 {} → Retired：{}（未经受理不得宣告退休完成）",
                 GeometryStateName(geometry_state), geometry_name.c_str());
        return false;
    }

    geometry_state = GeometryState::Retired;
    return true;
}

/* ── 池资源移交（R4 ②③）──────────────────────────────────────────────────────
 * DetachRetirePayload 是整个退休流程的**所有权分界点**：调用返回之后，本对象不再
 * 持有任何行号 / 区间，`~Geometry()` 退化成「只销毁 CPU 数据」的空壳，归还责任
 * 完全落在退休记录上。分界必须是一次性的，否则同一段区间会被归还两次，行号在
 * 两次归还之间被新几何体复用后又被释放，属于最坏的一类隐性损坏。
 *
 * 按状态分四种情形（返回值只回答「有没有进入 Closing」）：
 *
 * | 状态 | 行为 |
 * |------|------|
 * | `Active` | 转 Closing + 快照 + 交空 ⇒ 返回 true，记录按完整清单分步归还 |
 * | `Unpublished` | 从未注册，或注册中途回滚（可能仍留有 range）⇒ **同样快照并交空**，返回 false；调用方据 payload 建记录，没有持有的段各步自动空转 |
 * | `Closing` | 已经移交过一次 ⇒ 不重复快照，返回 false + 空载荷（旧记录还在负责归还） |
 * | `Retired` | 已完成退休 ⇒ 同上 |
 */

bool Geometry::DetachRetirePayload(GeometryRetirePayload &out)
{
    out = GeometryRetirePayload{};

    if (GeometryState::Closing == geometry_state || GeometryState::Retired == geometry_state)
    {
        // 已移交：清单在既有记录里，这里绝不能再快照一份，否则两段记录会重复归还。
        return false;
    }

    const bool was_active = (GeometryState::Active == geometry_state);
    if (was_active && !BeginGeometryClosing())
        return false;

    out.geometry_id               = geometry_id;

    out.meshlet_descriptor_offset = meshlet_descriptor_offset;
    out.meshlet_descriptor_count  = meshlet_count;
    out.meshlet_bounds_offset     = meshlet_bounds_offset;
    out.meshlet_bounds_count      = meshlet_count;
    out.meshlet_vertex_offset     = meshlet_vertex_offset;
    out.meshlet_vertex_count      = meshlet_vertex_count;
    out.meshlet_triangle_offset   = meshlet_triangle_offset;
    out.meshlet_triangle_count    = meshlet_triangle_count;
    out.meshlet_count             = meshlet_count;

    out.cluster_meta_offset       = cluster_meta_offset;
    out.cluster_meta_count        = cluster_count;
    out.cluster_descriptor_offset = cluster_descriptor_offset;
    out.cluster_descriptor_count  = cluster_count;
    out.cluster_bounds_offset     = cluster_bounds_offset;
    out.cluster_bounds_count      = cluster_count;
    out.cluster_group_offset      = cluster_group_offset;
    out.cluster_group_count       = cluster_group_count;
    out.cluster_member_offset     = cluster_member_offset;
    out.cluster_member_count      = cluster_member_count;
    out.cluster_leaf_id_offset    = cluster_leaf_id_offset;
    out.cluster_leaf_count        = cluster_leaf_count;
    out.cluster_dgf_offset        = cluster_dgf_block_offset;
    out.cluster_dgf_count         = cluster_dgf_block_count;
    out.cluster_count             = cluster_count;

    // 载荷里把「没有这一段」统一成 InvalidRowID，退休记录的守卫就与 ~Geometry() 同形；
    // 空段的 offset 本身不参与归还判断（count == 0 已经挡住），只是让快照自解释。
    if (0 == out.meshlet_count)
    {
        out.meshlet_descriptor_offset = kGeometryRetireInvalidRow;
        out.meshlet_bounds_offset     = kGeometryRetireInvalidRow;
    }
    if (0 == out.meshlet_vertex_count)   out.meshlet_vertex_offset   = kGeometryRetireInvalidRow;
    if (0 == out.meshlet_triangle_count) out.meshlet_triangle_offset = kGeometryRetireInvalidRow;
    if (0 == out.cluster_count)
    {
        out.cluster_meta_offset       = kGeometryRetireInvalidRow;
        out.cluster_descriptor_offset = kGeometryRetireInvalidRow;
        out.cluster_bounds_offset     = kGeometryRetireInvalidRow;
    }
    if (0 == out.cluster_group_count)  out.cluster_group_offset   = kGeometryRetireInvalidRow;
    if (0 == out.cluster_member_count) out.cluster_member_offset  = kGeometryRetireInvalidRow;
    if (0 == out.cluster_leaf_count)   out.cluster_leaf_id_offset = kGeometryRetireInvalidRow;
    if (0 == out.cluster_dgf_count)    out.cluster_dgf_offset     = kGeometryRetireInvalidRow;

    /* 交空本对象。offset 写 0（不是 InvalidRowID）与 ReleaseClusterTables() 的既有清空口径
     * 一致：0 是行池哨兵行，任何按行号寻址的读口都读不到有效数据；而 count 全部归零后，
     * ~Geometry() 里的 `!= InvalidRowID && count != 0` 与 `meshlet_count != 0` 守卫都成立为
     * 「无事可做」，`geometry_id == 0` 又挡住 ReleaseID —— 于是移交后的析构只剩 SAFE_CLEAR。 */
    geometry_id               = 0;
    mesh_draw_params_pool     = nullptr;

    meshlet_descriptor_offset = 0;
    meshlet_bounds_offset     = 0;
    meshlet_vertex_offset     = 0;
    meshlet_triangle_offset   = 0;
    meshlet_count             = 0;
    meshlet_vertex_count      = 0;
    meshlet_triangle_count    = 0;

    cluster_meta_offset       = 0;
    cluster_descriptor_offset = 0;
    cluster_bounds_offset     = 0;
    cluster_group_offset      = 0;
    cluster_member_offset     = 0;
    cluster_leaf_id_offset    = 0;
    cluster_dgf_block_offset  = 0;
    cluster_dgf_block_count   = 0;
    cluster_count             = 0;
    cluster_group_count       = 0;
    cluster_member_count      = 0;
    cluster_leaf_count        = 0;

    // 返回值只回答「是否从 Active 正常进入退休」：Unpublished 虽然也快照并交空，
    // 但它从没发布过，调用方不能把它当成「GPU 曾经引用过、需要证据才能归还」。
    return was_active;
}

// 基行清零：与 ReleaseClusterTables() 末段的 RefreshClusterGeometryBaseRow() 同一张表、
// 同一条写入口径，只是读退休载荷里的行号（对象字段此时已交空）。写全零行 = 「本几何无 DAG」，
// 生成内核据此跳过，不会指向已释放的池段。
bool Geometry::ClearRetiredClusterBaseRow(GlobalSSBOBufferRegistry *pool, uint32_t id)
{
    if (nullptr == pool || 0 == id)
        return true;            // 没有基行可清：不算失败，泵继续

    ssbo::ClusterGeometryBaseRow row{};

    if (!pool->Write(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool, id, row))
    {
        MLogErrorF(SceneGeo,"[Geometry] 退休基址行清零失败：geometry_id={}（保留全部 range/ID 等待重试）", id);
        return false;
    }

    return true;
}

Geometry::~Geometry()
{
    LogVerbose("~Geometry: "+geometry_name);

    // ── R4-d：析构 fail-closed ───────────────────────────────────────────────
    // 析构是**唯一**绕开退休泵的归还入口，而它恰恰最需要证据：调用点只知道「没人引用了」，
    // 不知道 GPU 是否还在读这些行号。F1 的教训就是拿帧号/时间当凭据，所以这里的口径是
    // **没有静默凭据就不归还**（判据与理由见 GeometryDtorDisposition 的表）。
    // 三条保持原样的路径：未发布过（GPU 从没见过）、关闭流程里「已关准入 + 已开退休闸」的点
    // （设备级静默已证明）、已退休（泵归还过）。因此健康流程的行为与日志逐字不变。
    const GeometryDtorDisposition disposition = ResolveDestructorDisposition();
    GlobalSSBOBufferRegistry*     pool        = mesh_draw_params_pool;

    switch (disposition)
    {
    case GeometryDtorDisposition::NothingToRelease:
        break;

    case GeometryDtorDisposition::ReleasedUnpublished:
    case GeometryDtorDisposition::ReleasedSilent:
        ReleasePoolRowsNow();
        break;

    case GeometryDtorDisposition::RefusedLivePinned:
        MLogErrorF(SceneGeo,"[Geometry] 析构绕过退休泵，拒绝立即归还（转 pin）：name={} state={} geometry_id={} meshlet={}/{}/{} cluster={}/{}/{}/{} owner_gen={} pool_gen={}",
                  geometry_name.c_str(), GeometryStateName(geometry_state), geometry_id,
                  meshlet_count, meshlet_vertex_count, meshlet_triangle_count,
                  cluster_count, cluster_group_count, cluster_member_count, cluster_leaf_count,
                  (unsigned long long)owner_generation,
                  (unsigned long long)pool->GetInstanceGeneration());
        if (!PinPoolRowsUntilProven("Geometry::~Geometry(live)"))
        {
            MLogErrorF(SceneGeo,"[Geometry] 转 pin 失败，行号可能仍处可分配集（需查注册表状态）：{}",
                      geometry_name.c_str());
        }
        break;

    case GeometryDtorDisposition::SkippedRetired:
        // 泵已按同一批行号归还过一次；再归还 = 同一行号被释放两次，第二次很可能被
        // 别人刚申请走的行号命中。只报错，绝不重复归还。
        if (HasPoolResourceResidue())
        {
            MLogErrorF(SceneGeo,"[Geometry] 已退休仍残留池资源（不变量被破坏），跳过归还：{} geometry_id={}",
                      geometry_name.c_str(), geometry_id);
        }
        break;

    case GeometryDtorDisposition::RefusedStaleGeneration:
        // 期间注册表被 Release()/重建过：这些行号现在属于别人，任何 Write/Release 都是踩人。
        // 连 IsActive 都不能信（同一数字在新代里已换主人）⇒ 完全不碰池，只记账报错。
        MLogErrorF(SceneGeo,"[Geometry] 注册表代不匹配，析构拒绝触碰池：{} geometry_id={} owner_gen={} pool_gen={}",
                  geometry_name.c_str(), geometry_id,
                  (unsigned long long)owner_generation,
                  (unsigned long long)pool->GetInstanceGeneration());
        pool->NoteRetireRefusal("Geometry::~Geometry(stale-generation)");
        break;
    }

    geometry_id = 0;
    mesh_draw_params_pool = nullptr;

    SAFE_CLEAR(geometry_data);

    if (skin_joints_buffer)
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(skin_joints_buffer);
        skin_joints_buffer = nullptr;
    }
    if (skin_weights_buffer)
    {
        ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(skin_weights_buffer);
        skin_weights_buffer = nullptr;
    }
}

bool Geometry::HasPoolResourceResidue() const
{
    // 与 GeometryRetirePayload::HasPoolResources() 同一口径（内容判定，不看记录位）。
    // 载荷里的 meshlet_descriptor/bounds_count 就是 meshlet_count（同批赋值），本类没有
    // 对应的独立成员，所以这里补 vertex/triangle 两段计数即可对齐；判定放宽只会偏保守。
    return geometry_id != 0
        || meshlet_count != 0
        || meshlet_vertex_count != 0
        || meshlet_triangle_count != 0
        || cluster_count != 0
        || cluster_group_count != 0
        || cluster_member_count != 0
        || cluster_leaf_count != 0;
}

GeometryDtorDisposition Geometry::ResolveDestructorDisposition() const
{
    if (nullptr == mesh_draw_params_pool)
        return GeometryDtorDisposition::NothingToRelease;   //从未注册，或已 DetachRetirePayload

    // 代校验必须先于状态：代不对时，状态也是上一代留下的，行号已换主人。
    if (0 != owner_generation
     && owner_generation != mesh_draw_params_pool->GetInstanceGeneration())
        return GeometryDtorDisposition::RefusedStaleGeneration;

    switch (geometry_state)
    {
    case GeometryState::Unpublished:
        //从没发布过 ⇒ 生成内核拿不到这些行号，立即归还是安全的（历史行为）。
        //
        //S2 把这条从「惯例」升成「结构性不变量 I1」：`RegisterMeshDrawParams()` 里
        //`MarkGeometryActive()` 是最后一个成功步骤，且每条中途失败路径都会
        //（a）先归还本轮的 range/ID、（b）把 `geometry_id` 抹回 0。
        //注册进行中确实存在「id != 0 且状态仍 Unpublished」的瞬时窗口，但它落在
        //发布调用自身的栈帧里（同一个对象、同一条线程，析构不可能插入其中）；
        //失败退出时窗口已被 (a)(b) 关闭。并且对外读取口只有 `GetPublishedGeometryID()`，
        //它对 Unpublished 一律返回 0 ⇒ 缓存侧（模板行 / 快照 / 线命令 / 4-ID 表）
        //根本缓存不到这个行号。
        //⇒ 立即归还不会与任何已提交的 GPU 读取撞车。若将来把发布改成跨线程
        //（或允许在发布中途析构），必须重新证明 (a)(b) 的原子性，否则这里要退回 pin。
        return GeometryDtorDisposition::ReleasedUnpublished;

    case GeometryState::Retired:
        //泵已完成归还；这里只剩可能的残留，交给析构报错，不再触碰池。
        return GeometryDtorDisposition::SkippedRetired;

    case GeometryState::Active:
    case GeometryState::Closing:
        //只有「准入已关 + 退休已开闸」才是被证明过的静默点：GraphicsContext 在 StopAdmissions 段
        //关准入，在 RetireResources 段（设备级静默已证明）才开退休闸。两位默认都是开的，
        //所以**单看退休位等于没证据**（F1 的老路）；运行时（准入还开着）直接删活动几何体
        //拿不到任何凭据 ⇒ 只能转 pin。
        return (!mesh_draw_params_pool->AreAdmissionsOpen()
             &&  mesh_draw_params_pool->IsGPURetireOpen())
            ? GeometryDtorDisposition::ReleasedSilent
            : GeometryDtorDisposition::RefusedLivePinned;
    }

    //状态值越界（内存被写坏等）：按最保守的处置走。
    return GeometryDtorDisposition::RefusedLivePinned;
}

void Geometry::ReleasePoolRowsNow()
{
    if (nullptr == mesh_draw_params_pool)
        return;

    //这里的归还**不需要**自己判断 GPU 是否还在读：调用点已具备静默凭据（未发布 / 闸门已开），
    //且注册表的退休闸门在闸门关闭期间本就会把这些调用转为 pin（R4-pre-b）。
    // IsActive 守卫只是为了不向池提交已被回收/从未成立的行号（池 Reset 后 IsActive 恒假 ⇒ 空操作）。
    ReleaseClusterTables(mesh_draw_params_pool);

    if (meshlet_vertex_count != 0)
        mesh_draw_params_pool->ReleaseRowRange(
            ::hgl::scene::GlobalSSBOType::MeshletVertexPool,
            meshlet_vertex_offset,
            meshlet_vertex_count);
    if (meshlet_triangle_count != 0)
        mesh_draw_params_pool->ReleaseRowRange(
            ::hgl::scene::GlobalSSBOType::MeshletTrianglePool,
            meshlet_triangle_offset,
            meshlet_triangle_count);
    if (cluster_dgf_block_count != 0)
        mesh_draw_params_pool->ReleaseRowRange(
            ::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool,
            cluster_dgf_block_offset,
            cluster_dgf_block_count);

    if (geometry_id != 0
     && mesh_draw_params_pool->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id))
        mesh_draw_params_pool->ReleaseID(geometry_id);

    geometry_id = 0;
    meshlet_count = 0;
    meshlet_vertex_count = 0;
    meshlet_triangle_count = 0;
    meshlet_descriptor_offset = 0;
    meshlet_bounds_offset = 0;
    meshlet_vertex_offset = 0;
    meshlet_triangle_offset = 0;
    cluster_dgf_block_offset = 0;
    cluster_dgf_block_count = 0;
}

bool Geometry::PinPoolRowsUntilProven(const char *reason)
{
    if (nullptr == mesh_draw_params_pool)
        return true;

    bool all_pinned = true;

    //逐行 ReleaseDeferred：行保持 Active，绝不进可分配集，直到关闭流程在证明静默的点上
    //用同一 owner（注册表闸门地址）调 CollectRetiredRowPools(UINT64_MAX) 才真正回收。
    //owner 传空会被当成另一个回收域 ⇒ 永不回收，所以闸门指针为空时只能按失败处理。
    auto pin_range = [&](::hgl::scene::GlobalSSBOType type, uint32_t first, uint32_t count)
    {
        if (0 == count)
            return;

        if (::hgl::render::vulkan::ArenaRangePool *range = mesh_draw_params_pool->GetRangePool(type))
        {
            if (nullptr == range->GetRetireGate())
            {
                all_pinned = false;
                return;
            }

            if (range->IsPendingRelease(first))
                return;
            if (!range->IsActive(first))
                return;
            if (!range->ReleaseDeferred(first, count, UINT64_MAX, range->GetRetireGate()))
                all_pinned = false;
            return;
        }

        ::hgl::render::vulkan::ActiveRowPool* rows = mesh_draw_params_pool->GetPool(type);
        if (nullptr == rows || nullptr == rows->GetRetireGate())
        {
            all_pinned = false;
            return;
        }

        const void* gate = rows->GetRetireGate();
        for (uint32_t i = 0; i < count; ++i)
        {
            const uint32_t id = first + i;
            if (rows->IsPendingRelease(id))
                continue;                                   //已 pin 过，重复受理会被池拒绝
            if (!rows->IsActive(id))
                continue;                                   //从未成立/已被回收：无需 pin
            if (!rows->ReleaseDeferred(id, UINT64_MAX, gate))
                all_pinned = false;
        }
    };

    if (cluster_count != 0 || cluster_group_count != 0
     || cluster_member_count != 0 || cluster_leaf_count != 0)
    {
        if (cluster_meta_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_count != 0)
            pin_range(::hgl::scene::GlobalSSBOType::ClusterMetaPool, cluster_meta_offset, cluster_count);
        if (cluster_descriptor_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_count != 0)
            pin_range(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool, cluster_descriptor_offset, cluster_count);
        if (cluster_bounds_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_count != 0)
            pin_range(::hgl::scene::GlobalSSBOType::ClusterBoundsPool, cluster_bounds_offset, cluster_count);
        if (cluster_group_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_group_count != 0)
            pin_range(::hgl::scene::GlobalSSBOType::ClusterGroupPool, cluster_group_offset, cluster_group_count);
        if (cluster_member_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_member_count != 0)
            pin_range(::hgl::scene::GlobalSSBOType::ClusterMemberPool, cluster_member_offset, cluster_member_count);
    }
    if (cluster_dgf_block_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_dgf_block_count != 0)
        pin_range(::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool, cluster_dgf_block_offset, cluster_dgf_block_count);

    if (meshlet_vertex_count != 0)
        pin_range(::hgl::scene::GlobalSSBOType::MeshletVertexPool, meshlet_vertex_offset, meshlet_vertex_count);
    if (meshlet_triangle_count != 0)
        pin_range(::hgl::scene::GlobalSSBOType::MeshletTrianglePool, meshlet_triangle_offset, meshlet_triangle_count);

    if (geometry_id != 0)
        pin_range(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id, 1);

    //字段清零，避免同一析构/后续路径二次处置；行号本身仍在池里被 pin 住（对象字段清了不会放行）。
    cluster_meta_offset = 0;
    cluster_descriptor_offset = 0;
    cluster_bounds_offset = 0;
    cluster_group_offset = 0;
    cluster_member_offset = 0;
    cluster_leaf_id_offset = 0;
    cluster_dgf_block_offset = 0;
    cluster_dgf_block_count = 0;
    cluster_count = 0;
    cluster_group_count = 0;
    cluster_member_count = 0;
    cluster_leaf_count = 0;
    meshlet_count = 0;
    meshlet_vertex_count = 0;
    meshlet_triangle_count = 0;
    meshlet_descriptor_offset = 0;
    meshlet_bounds_offset = 0;
    meshlet_vertex_offset = 0;
    meshlet_triangle_offset = 0;
    geometry_id = 0;

    //与 ActiveRowPool 闸门 pin 同一记账口径，关闭报告的「拒绝退休」计数会包含它。
    if (nullptr != reason)
        mesh_draw_params_pool->NoteRetireRefusal(reason);

    return all_pinned;
}

bool Geometry::SetMeshletData(const MeshletGeometryData &data)
{
    if (geometry_id != 0 || !data.IsValid())
        return false;

    meshlet_data = data;
    return true;
}

void Geometry::ReleaseClusterTables(GlobalSSBOBufferRegistry *pool)
{
    if (!pool)
        return;

    if (cluster_meta_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterMetaPool, cluster_meta_offset, cluster_count);
    if (cluster_descriptor_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool, cluster_descriptor_offset, cluster_count);
    if (cluster_bounds_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterBoundsPool, cluster_bounds_offset, cluster_count);
    if (cluster_group_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_group_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterGroupPool, cluster_group_offset, cluster_group_count);
    if (cluster_member_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_member_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterMemberPool, cluster_member_offset, cluster_member_count);
    if (cluster_dgf_block_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && cluster_dgf_block_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool, cluster_dgf_block_offset, cluster_dgf_block_count);

    cluster_meta_offset = 0;
    cluster_descriptor_offset = 0;
    cluster_bounds_offset = 0;
    cluster_group_offset = 0;
    cluster_member_offset = 0;
    cluster_leaf_id_offset = 0;
    cluster_dgf_block_offset = 0;
    cluster_dgf_block_count = 0;
    cluster_count = 0;
    cluster_group_count = 0;
    cluster_member_count = 0;
    cluster_leaf_count = 0;

    // 一号双表（C3-W5）：基址行随表一起清空，否则残留基址会让生成内核指向已释放的池段。
    if (geometry_id != 0)
        RefreshClusterGeometryBaseRow();
}

// C3-W5：刷新 geometry 基址行（行号 = geometry_id，与 MeshDrawParams 同 ID 索引）。
// 与 RefreshGeometryAABBRow 同款口径：未注册（geometry_id == 0）或无池时直接返回；
// cluster_count == 0 时写全 0 行 = 「本几何无 DAG」，生成内核据此跳过而不是读到脏基址。
bool Geometry::RefreshClusterGeometryBaseRow()
{
    if (!mesh_draw_params_pool || geometry_id == 0)
        return true;

    ssbo::ClusterGeometryBaseRow row{};
    row.cluster_first   = cluster_meta_offset;
    row.cluster_count   = cluster_count;
    row.group_first     = cluster_group_offset;
    row.group_count     = cluster_group_count;
    row.descriptor_first = cluster_descriptor_offset;
    row.bounds_first    = cluster_bounds_offset;
    row.member_first    = cluster_member_offset;
    row.member_count    = cluster_member_count;
    row.vertex_first    = meshlet_vertex_offset;
    row.leaf_count      = cluster_leaf_count;
    row.flags           = (cluster_count != 0 ? ssbo::kClusterGeometryBaseFlagHasDag : 0u)
                        | (cluster_dgf_block_count != 0 ? ssbo::kClusterGeometryBaseFlagDgf : 0u);
    row.triangle_first  = meshlet_triangle_offset;
    row.dgf_first       = cluster_dgf_block_offset;

    if (!mesh_draw_params_pool->Write(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool, geometry_id, row))
    {
        MLogErrorF(SceneGeo,"[Geometry] Cluster 基址行写入失败：name={} geometry_id={}",
                  geometry_name.c_str(), geometry_id);
        return false;
    }
    return true;
}

// 阶段 C1：Cluster DAG 全量表上传（契约 §4 / plan §0.12b C1）。
//
// 与「叶发布表」的区别只在**行集**：这里上传全部 cluster（行号 = 稳定 cluster ID），
// 描述符里的 vertex/triangle/bounds 偏移仍指向本次已申请的同一段 Meshlet 池数据，
// 因此不产生第二份几何池。上传后立刻按字段逐项对拍，任何不一致都整体回滚（保持可重试）。
bool Geometry::UploadClusterTables(GlobalSSBOBufferRegistry *pool,
                                   const uint32_t mesh_vertex_base, const uint32_t mesh_vertex_count,
                                   const uint32_t mesh_triangle_base, const uint32_t mesh_triangle_count)
{
    if (!pool || !meshlet_data.HasClusterDag())
        return true;   // 无 DAG：不是失败，也不需要上传

    const ClusterGeometryData &src = meshlet_data.clusters;
    if (!src.IsValid())
    {
        MLogErrorF(SceneGeo,"[Geometry] Cluster DAG 数据不合法，拒绝上传：{}", geometry_name.c_str());
        return false;
    }

    const uint32_t count = static_cast<uint32_t>(src.metas.GetCount());
    const uint32_t group_count = static_cast<uint32_t>(src.groups.GetCount());
    const uint32_t member_count = static_cast<uint32_t>(src.members.GetCount());
    const uint32_t leaf_count = static_cast<uint32_t>(src.leaf_ids.GetCount());
    const uint32_t dgf_count = static_cast<uint32_t>(meshlet_data.dgf_blocks.GetCount());

    // 失败回滚必须按**本次已申请到**的区间释放：cluster_count 等成员只在成功后赋值，
    // 用它们判断会漏掉「申请到一半、后面失败」的情况（池行泄漏 ⇒ 下次重试容量不足）。
    const auto rollback = [&]()
    {
        if (cluster_meta_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterMetaPool, cluster_meta_offset, count);
        if (cluster_descriptor_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool, cluster_descriptor_offset, count);
        if (cluster_bounds_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterBoundsPool, cluster_bounds_offset, count);
        if (cluster_group_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterGroupPool, cluster_group_offset, group_count);
        if (cluster_member_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID)
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterMemberPool, cluster_member_offset, member_count);
        if (cluster_dgf_block_offset != ::hgl::render::vulkan::ActiveRowPool::InvalidRowID && dgf_count != 0)
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool, cluster_dgf_block_offset, dgf_count);

        cluster_meta_offset = 0;
        cluster_descriptor_offset = 0;
        cluster_bounds_offset = 0;
        cluster_group_offset = 0;
        cluster_member_offset = 0;
        cluster_leaf_id_offset = 0;
        cluster_dgf_block_offset = 0;
        cluster_dgf_block_count = 0;
    };

    cluster_meta_offset = pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::ClusterMetaPool, count);
    cluster_descriptor_offset =
        cluster_meta_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID ? ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        : pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool, count);
    cluster_bounds_offset =
        cluster_descriptor_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID ? ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        : pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::ClusterBoundsPool, count);
    cluster_group_offset =
        cluster_bounds_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID ? ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        : pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::ClusterGroupPool, group_count);
    cluster_member_offset =
        cluster_group_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID ? ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        : pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::ClusterMemberPool, member_count);
    cluster_dgf_block_offset =
        cluster_member_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID ? ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        : (dgf_count == 0 ? 0u : pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool, dgf_count));

    if (cluster_meta_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        || cluster_descriptor_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        || cluster_bounds_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        || cluster_group_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        || cluster_member_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID
        || (dgf_count != 0 && cluster_dgf_block_offset == ::hgl::render::vulkan::ActiveRowPool::InvalidRowID))
    {
        rollback();
        MLogErrorF(SceneGeo,"[Geometry] Cluster 池容量不足（cluster={} group={} member={} leaf={} dgf={}）：{}",
                  count, group_count, member_count, leaf_count, dgf_count, geometry_name.c_str());
        return false;
    }

    // GPU-Native：src.descriptors 已带几何内 0 基局部偏移，直接整段上传，不做 CPU 重定位。
    (void)mesh_vertex_base;
    (void)mesh_vertex_count;
    (void)mesh_triangle_base;
    (void)mesh_triangle_count;

    const bool written = pool->WriteRowRange(::hgl::scene::GlobalSSBOType::ClusterMetaPool, cluster_meta_offset,
                               src.metas.GetData(), count)
        && pool->WriteRowRange(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool, cluster_descriptor_offset,
                               src.descriptors.GetData(), count)
        && pool->WriteRowRange(::hgl::scene::GlobalSSBOType::ClusterBoundsPool, cluster_bounds_offset,
                               src.bounds.GetData(), count)
        && pool->WriteRowRange(::hgl::scene::GlobalSSBOType::ClusterGroupPool, cluster_group_offset,
                               src.groups.GetData(), group_count)
        && pool->WriteRowRange(::hgl::scene::GlobalSSBOType::ClusterMemberPool, cluster_member_offset,
                               src.members.GetData(), member_count)
        && (dgf_count == 0
            || pool->WriteRowRange(::hgl::scene::GlobalSSBOType::ClusterDgfBlockPool, cluster_dgf_block_offset,
                                   meshlet_data.dgf_blocks.GetData(), dgf_count));

    if (!written)
    {
        rollback();
        MLogErrorF(SceneGeo,"[Geometry] Cluster 表上传失败：{}", geometry_name.c_str());
        return false;
    }

    // 全量回读对拍仅作为显式诊断：正常路径信任刚写入的 GPU-Native 段，不在每次加载做逐行 memcmp。
    if (ULRE_DEBUG_ON(Geometry))
    {
    // 回读对拍（逐字段，不是只比长度）：池里必须是刚写进去的那张表。
    bool verified = true;
    const auto *back_meta =
        static_cast<const ssbo::ClusterMetaRow *>(pool->GetRangePool(::hgl::scene::GlobalSSBOType::ClusterMetaPool)->RowCPU(cluster_meta_offset));
    const auto *back_desc =
        static_cast<const ssbo::MeshletDescriptorRow *>(pool->GetRangePool(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool)->RowCPU(cluster_descriptor_offset));
    const auto *back_bounds =
        static_cast<const ssbo::MeshletBoundsRow *>(pool->GetRangePool(::hgl::scene::GlobalSSBOType::ClusterBoundsPool)->RowCPU(cluster_bounds_offset));
    const auto *back_groups =
        static_cast<const ssbo::ClusterGroupRow *>(pool->GetRangePool(::hgl::scene::GlobalSSBOType::ClusterGroupPool)->RowCPU(cluster_group_offset));
    const auto *back_members =
        static_cast<const ssbo::ClusterMemberRow *>(pool->GetRangePool(::hgl::scene::GlobalSSBOType::ClusterMemberPool)->RowCPU(cluster_member_offset));

    if (!back_meta || !back_desc || !back_bounds || !back_groups || !back_members)
        verified = false;

    for (uint32_t c = 0; verified && c < count; ++c)
        verified = memcmp(&back_meta[c], &src.metas[int(c)], sizeof(ssbo::ClusterMetaRow)) == 0
            && memcmp(&back_desc[c], &src.descriptors[int(c)], sizeof(ssbo::MeshletDescriptorRow)) == 0
            && memcmp(&back_bounds[c], &src.bounds[int(c)], sizeof(ssbo::MeshletBoundsRow)) == 0;
    for (uint32_t g = 0; verified && g < group_count; ++g)
        verified = memcmp(&back_groups[g], &src.groups[int(g)], sizeof(ssbo::ClusterGroupRow)) == 0;
    for (uint32_t m = 0; verified && m < member_count; ++m)
        verified = back_members[m].cluster_index == src.members[int(m)].cluster_index;
    for (uint32_t k = 0; verified && k < leaf_count; ++k)
        verified = src.leaf_ids[int(k)].cluster_index < count
            && (k == 0 || src.leaf_ids[int(k - 1)].cluster_index < src.leaf_ids[int(k)].cluster_index);

    if (!verified)
    {
        rollback();
        MLogErrorF(SceneGeo,"[Geometry] Cluster 表回读对拍失败（已回滚）：{}", geometry_name.c_str());
        return false;
    }
    }

    cluster_count = count;
    cluster_group_count = group_count;
    cluster_member_count = member_count;
    cluster_leaf_count = leaf_count;
    cluster_dgf_block_count = dgf_count;

    MLogInfoF(SceneGeo,"[Geometry] Cluster 全量表已上传：{}（cluster={} group={} member={} leaf={} dgf={}，行号=稳定 cluster ID）",
             geometry_name.c_str(), count, group_count, member_count, leaf_count, dgf_count);
    return true;
}

const VkDeviceSize Geometry::GetVertexCount()const
{
    return geometry_data->GetVertexCount();
}

const uint32_t Geometry::GetVertexAttribBufferCount()const
{
    return geometry_data->GetVertexAttribBufferCount();
}

const int Geometry::GetVertexAttribBufferIndex(const ::hgl::render::VertexSemantic semantic)const
{
    return geometry_data->GetVertexAttribBufferIndex(semantic);
}

::hgl::render::vulkan::VertexAttribBuffer *Geometry::GetVertexAttribBuffer(const int vab_index)const
{
    return geometry_data->GetVertexAttribBuffer(vab_index);
}

::hgl::render::vulkan::VertexAttribBuffer *Geometry::GetVertexAttribBuffer(const ::hgl::render::VertexSemantic semantic)const
{
    return geometry_data->GetVertexAttribBuffer(semantic);
}

VkBuffer Geometry::GetVkBuffer(const int index)const
{
    ::hgl::render::vulkan::VertexAttribBuffer *vab=GetVertexAttribBuffer(index);
    if(!vab)return(VK_NULL_HANDLE);
    return vab->GetVkBuffer();
}

VkBuffer Geometry::GetVkBuffer(const ::hgl::render::VertexSemantic semantic)const
{
    ::hgl::render::vulkan::VertexAttribBuffer *vab=GetVertexAttribBuffer(semantic);
    if(!vab)return(VK_NULL_HANDLE);
    return vab->GetVkBuffer();
}

const int32_t Geometry::GetVertexOffset()const
{
    return geometry_data->GetVertexOffset();
}

const uint32_t Geometry::GetIndexCount()const
{
    return geometry_data->GetIndexCount();
}

const GeometryVertexFormat &Geometry::GetGeometryVertexFormat()const
{
    return geometry_data->GetGeometryVertexFormat();
}

::hgl::render::vulkan::IndexBuffer *Geometry::GetIBO()const
{
    return geometry_data->GetIBO();
}

BufferHandle Geometry::GetIBOHandle()const
{
    return geometry_data ? geometry_data->GetIBOHandle() : BufferHandle();
}

const uint32_t Geometry::GetFirstIndex()const
{
    return geometry_data->GetFirstIndex();
}

GeometryBufferPool *Geometry::GetGeometryBufferPool()const
{
    return geometry_data->GetGeometryBufferPool();
}

void Geometry::RefreshGeometryAABBRow()
{
    if (!mesh_draw_params_pool || geometry_id == 0)
        return;

    const auto &src = bounding_volumes.aabb;
    ::hgl::mtl::GeometryAABB aabb{};

    if (src.IsValid())
    {
        const auto center = src.GetCenter();
        const auto extent = src.GetExtent();

        aabb.center[0]  = center.x;
        aabb.center[1]  = center.y;
        aabb.center[2]  = center.z;
        aabb.center[3]  = src.GetDiagonal() * 0.5f;   // 外接球半径：与 CPU 侧同式（半对角线长）
        aabb.extents[0] = extent.x;
        aabb.extents[1] = extent.y;
        aabb.extents[2] = extent.z;
    }
    else
    {
        // 无有效本地 AABB ⇒ 「始终可见」哨兵（缺数据不得导致被剔除）
        aabb.center[3] = GlobalSSBOBufferRegistry::kAlwaysVisibleRadius;
    }

    if (!mesh_draw_params_pool->WriteGeometryAABB(geometry_id,aabb))
        MLogErrorF(SceneGeo,"[Geometry] 写 GeometryAABB 行失败：geometry_id={}（一号双表要求与 MeshDrawParams 成对）",
                  geometry_id);
}

void Geometry::RollbackMeshDrawParamsRegistration(GlobalSSBOBufferRegistry *pool)
{
    if (!pool)
        return;

    // 先把 geometry_id 摘下：ReleaseClusterTables 末尾会在 ID 非 0 时重刷基址行，
    // 而本函数正是「基址行写不出去」的失败路径，重刷只会再报一次同样的错误。
    const uint32_t id_to_release = geometry_id;
    geometry_id = 0;

    ReleaseClusterTables(pool);

    if (meshlet_vertex_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool, meshlet_vertex_offset, meshlet_vertex_count);
    if (meshlet_triangle_count != 0)
        pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool, meshlet_triangle_offset, meshlet_triangle_count);

    meshlet_descriptor_offset = 0;
    meshlet_bounds_offset = 0;
    meshlet_vertex_offset = 0;
    meshlet_triangle_offset = 0;
    meshlet_count = 0;
    meshlet_vertex_count = 0;
    meshlet_triangle_count = 0;
    cluster_dgf_block_offset = 0;
    cluster_dgf_block_count = 0;

    if (id_to_release != 0 && pool->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, id_to_release))
        pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, id_to_release);

    mesh_draw_params_pool = nullptr;
    owner_generation = 0;
    // 状态保持 Unpublished：本次注册从未发布成功，不留「有行号但 GPU 读不到」的第三种情形。
}

bool Geometry::RegisterMeshDrawParams(GlobalSSBOBufferRegistry *pool, ::hgl::render::vulkan::Device *dev)
{
    if (!pool || !dev || !geometry_data)
        return false;

    // 退休中的几何体禁止再走注册路径：状态机是单向的，重发布会让「已受理退休」的对象
    // 重新变成 GPU 可见引用，而退休记录已经在按步骤归还它的行。
    if (IsRetiring())
    {
        LogErrorF("[Geometry] 拒绝在 {} 状态下重新注册：{}",
                 GeometryStateName(geometry_state), geometry_name.c_str());
        return false;
    }

    // 已发布过的几何体重注册（刷新内容）：手上的 geometry_id 必须仍属于当前注册表实例。
    // 代不一致 ⇒ 期间注册表被 Release/重建过，旧行号已失去意义，继续 Write 会写进
    // 别人新拿到的行。此处拒绝并把状态退回 Unpublished，交由退休/重建路径处理。
    if (geometry_id != 0 && GeometryState::Active == geometry_state
     && owner_generation != pool->GetInstanceGeneration())
    {
        LogErrorF("[Geometry] 注册表代不匹配（缓存代 {} / 当前代 {}），拒绝重注册：{}",
                 (unsigned long long)owner_generation,
                 (unsigned long long)pool->GetInstanceGeneration(), geometry_name.c_str());
        return false;
    }

    mesh_draw_params_pool = pool;
    owner_generation = pool->GetInstanceGeneration();
    const bool acquired_geometry_id = geometry_id == 0;

    ::hgl::mtl::MeshDrawParams params{};
    params.index_base = static_cast<uint32_t>(GetFirstIndex());
    params.vertex_base = static_cast<uint32_t>(GetVertexOffset());
    params.is_indexed = (GetIBO() && GetIndexCount() > 0) ? 1u : 0u;
    // 绘制元素数不再混装进一个字段：下游按 is_indexed 在 index_count / vertex_count 之间择一
    // （B3-ii；旧 total_vertices 有索引时存的是 index_count，GPU 侧无法自辨）。
    params.index_count       = static_cast<uint32_t>(GetIndexCount());
    params.vertex_count      = static_cast<uint32_t>(GetVertexCount());
    params.data_index_count  = static_cast<uint32_t>(GetIndexCount());
    params.data_vertex_count = static_cast<uint32_t>(GetVertexCount());
    params.char_height = 0.0f;
    params.first_instance = 0;

    const auto &gvf = GetGeometryVertexFormat();
    for (uint32_t i = 0; i < gvf.GetCount(); ++i)
    {
        const auto *attr = gvf.Get(i);
        if (!attr || attr->semantic == ::hgl::render::VertexSemantic::Unknown)
            continue;

        const VkBuffer buf = GetVkBuffer(attr->semantic);
        if (buf == VK_NULL_HANDLE)
            continue;

        const uint64_t addr = dev->GetBufferDeviceAddressAligned16(buf);
        switch (attr->semantic)
        {
        case ::hgl::render::VertexSemantic::Position:    params.addr_position = addr; break;
        case ::hgl::render::VertexSemantic::TexCoord:    params.addr_uv = addr; break;
        case ::hgl::render::VertexSemantic::Normal:      params.addr_ntb = addr; break;
        case ::hgl::render::VertexSemantic::Color:       params.addr_color = addr; break;
        case ::hgl::render::VertexSemantic::Luminance:   params.addr_luminance = addr; break;
        case ::hgl::render::VertexSemantic::TransformID: params.addr_transform_id = addr; break;
        case ::hgl::render::VertexSemantic::Size:        params.addr_size = addr; break;
        default: break;
        }
    }

    if (auto *ibo = GetIBO())
    {
        params.addr_index = dev->GetBufferDeviceAddressAligned16(ibo->GetVkBuffer());
    }

    if (skin_joints_buffer && skin_weights_buffer)
    {
        params.addr_skin_joints = dev->GetBufferDeviceAddressAligned16(skin_joints_buffer->GetBuffer());
        params.addr_skin_weights = dev->GetBufferDeviceAddressAligned16(skin_weights_buffer->GetBuffer());
    }

    if (geometry_id == 0)
    {
        geometry_id = pool->Acquire(params);

        if (geometry_id == 0)
            return false;
    }
    else
    {
        if (!pool->Write(geometry_id, params))
            return false;
    }

    if (!meshlet_data.vertices.IsEmpty() || meshlet_data.HasClusterDag())
    {
        if (!meshlet_data.IsValid())
        {
            MLogErrorF(SceneGeo,"[Geometry] Meshlet data is malformed: {}", geometry_name.c_str());
            if (acquired_geometry_id)
            {
                pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id);
                geometry_id = 0;
                mesh_draw_params_pool = nullptr;
                owner_generation = 0;
            }
            return false;
        }

        const uint32_t descriptor_count = meshlet_data.HasClusterDag()
            ? static_cast<uint32_t>(meshlet_data.clusters.descriptors.GetCount())
            : static_cast<uint32_t>(meshlet_data.descriptors.GetCount());
        const uint32_t vertex_count =
            static_cast<uint32_t>(meshlet_data.vertices.GetCount());
        const uint32_t triangle_count =
            static_cast<uint32_t>(meshlet_data.triangles.GetCount());

        const uint32_t vertex_offset =
            pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool, vertex_count);
        const uint32_t triangle_offset =
            (triangle_count == 0u) ? 0u
            : (vertex_offset == uint32_t(-1) ? uint32_t(-1)
               : pool->AcquireRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool, triangle_count));

        if (vertex_offset == uint32_t(-1)
            || (triangle_count != 0u && triangle_offset == uint32_t(-1)))
        {
            if (vertex_offset != uint32_t(-1))
                pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool, vertex_offset, vertex_count);
            if (triangle_count != 0u && triangle_offset != uint32_t(-1))
                pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool, triangle_offset, triangle_count);
            if (acquired_geometry_id)
            {
                pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id);
                geometry_id = 0;
                mesh_draw_params_pool = nullptr;
                owner_generation = 0;
            }
            MLogErrorF(SceneGeo,"[Geometry] Meshlet pool capacity exhausted: {} desc={} vertex={} triangle={}",
                      geometry_name.c_str(), descriptor_count, vertex_count, triangle_count);
            return false;
        }

        const bool uploaded =
            pool->WriteRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool,
                                vertex_offset, meshlet_data.vertices.GetData(), vertex_count)
            && (triangle_count == 0u
                || pool->WriteRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool,
                                       triangle_offset, meshlet_data.triangles.GetData(), triangle_count));

        if (!uploaded)
        {
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool, vertex_offset, vertex_count);
            if (triangle_count != 0u)
                pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool, triangle_offset, triangle_count);
            if (acquired_geometry_id)
            {
                pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id);
                geometry_id = 0;
                mesh_draw_params_pool = nullptr;
                owner_generation = 0;
            }
            MLogErrorF(SceneGeo,"[Geometry] Meshlet pool upload failed: {}", geometry_name.c_str());
            return false;
        }

        // 阶段 C1：全量 cluster 表（行号 = 稳定 cluster ID）。放在四个池数组回收之前：
        // 失败时要能整体回滚并让调用方重试（CPU 侧数据仍在）。
        if (!UploadClusterTables(pool, vertex_offset, vertex_count, triangle_offset, triangle_count))
        {
            pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletVertexPool, vertex_offset, vertex_count);
            if (triangle_count != 0u)
                pool->ReleaseRowRange(::hgl::scene::GlobalSSBOType::MeshletTrianglePool, triangle_offset, triangle_count);
            if (acquired_geometry_id)
            {
                pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, geometry_id);
                geometry_id = 0;
                mesh_draw_params_pool = nullptr;
                owner_generation = 0;
            }
            return false;
        }

        meshlet_descriptor_offset = 0;
        meshlet_bounds_offset = 0;
        meshlet_vertex_offset = vertex_offset;
        meshlet_triangle_offset = triangle_offset;
        meshlet_count = meshlet_data.HasClusterDag()
            ? static_cast<uint32_t>(meshlet_data.clusters.leaf_ids.GetCount())
            : descriptor_count;
        meshlet_vertex_count = vertex_count;
        meshlet_triangle_count = triangle_count;
        meshlet_data.descriptors.ClearAndDeallocate();
        meshlet_data.bounds.ClearAndDeallocate();
        meshlet_data.vertices.ClearAndDeallocate();
        meshlet_data.triangles.ClearAndDeallocate();
        meshlet_data.dgf_blocks.ClearAndDeallocate();
    }

    // ── 一号双表：AABB 行与 MeshDrawParams 行同 ID 索引，经唯一写入口刷新 ──
    // （本函数只负责"行已就位"；AABB 的**来源变化**由 SetBoundingVolumes 再刷一次 ——
    //   实测：CreateWithAABB 是"先 Create() 后 SetBoundingVolumes"，只写一次会停在哨兵。）
    RefreshGeometryAABBRow();

    // 同样在末尾刷 Cluster 基址行：此时 cluster_*_offset 已全部就位（或全 0 = 无 DAG）。
    // 写失败必须让注册失败：否则几何会在池里“存在”，但生成内核按 geometry_id 读到 0 行并静默跳过。
    if (!RefreshClusterGeometryBaseRow())
    {
        MLogErrorF(SceneGeo,"[Geometry] 注册失败：Cluster 基址行无法发布（geometry_id={}）", geometry_id);
        // 新 acquiring 的 ID：整体回滚，回到 Unpublished。旧行为是直接 return false，
        // 把已拿到的 ID + 8 段行号留在对象里（调用方忽略返回值 ⇒ 只能等析构兜底），
        // 那会让状态机出现「有行号但从未发布」的第三种情形。
        // 重注册（ID 不是本次拿的）不动：原有行号仍在使用，回滚反而会造成悬空引用。
        if (acquired_geometry_id)
            RollbackMeshDrawParamsRegistration(pool);
        return false;
    }

    // 发布点：ID 与 8 段行号在位 + 一号双表两行都写成功，才进入 Active。
    if (!MarkGeometryActive())
    {
        if (acquired_geometry_id)
            RollbackMeshDrawParamsRegistration(pool);
        return false;
    }

    return true;
}

}//namespace hgl::scene
