#include<hgl/scene/asset/GeometryRetirement.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/scene/asset/GeometryAsset.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>

namespace hgl::scene
{

GeometryRetireRecord::GeometryRetireRecord(GeometryAsset *in_asset,
                                           Geometry *in_geometry,
                                           GlobalSSBOBufferRegistry *in_pool,
                                           uint64_t in_generation,
                                           const GeometryRetirePayload &in_payload)
{
    asset               = in_asset;
    geometry            = in_geometry;
    pool                = in_pool;
    owner_generation    = in_generation;
    payload             = in_payload;
    released_bits       = RB_NONE;
}

GeometryRetireStage GeometryRetireRecord::StageOf() const
{
    if (HasBit(RB_ALL))                       return GeometryRetireStage::Complete;
    if (HasBit(RB_POOL_RELEASED_ALL))         return GeometryRetireStage::PoolDone;
    if (HasBit(RB_BASE_ROW_CLEARED | RB_CLUSTER_ALL | RB_MESHLET_ALL))
                                              return GeometryRetireStage::RangesDone;
    if (HasBit(RB_BASE_ROW_CLEARED))          return GeometryRetireStage::BaseCleared;
    return GeometryRetireStage::Pending;
}

bool GeometryRetireRecord::PoolGenerationMismatch(const GlobalSSBOBufferRegistry *current) const
{
    if (nullptr == current)   return true;        //注册表已销毁：无从校验，按不匹配处理
    if (nullptr == pool)      return false;       //没有池：本来就不归还
    if (0 == owner_generation) return false;      //从未注册：payload 必然为空
    return owner_generation != current->GetInstanceGeneration();
}

GeometryRetireGate GeometryRetireProbeGate(const GeometryRetireRecord &record,
                                          const uint64_t proven_completed_epoch)
{
    // ⓪-a 身份仍被借用持有 ⇒ 载荷根本没交还到本记录手里（槽表扣留到最后一次 ReturnBorrow）。
    // 这一条必须排在所有「无池资源就放行」的早退**之前**：末段销毁的是 CPU 侧对象，
    // 与有没有 GPU 行号无关；借用者手上的指针此刻仍然有效，delete 就是直接的 use-after-free。
    // 可恢复：注册器每轮泵先 TakePendingReleased 接回载荷并清 identity_deferred。
    if (record.identity_deferred)       return GeometryRetireGate::BorrowHeld;

    // ①~④ 已走完 ⇒ 剩下的只有销毁 CPU 侧对象，不需要任何 GPU 静默证据。
    // 闸门只管「还有没有东西要还」，不能把收尾也拦死，否则记录永远出不了表。
    if (!record.HoldsPoolResources())   return GeometryRetireGate::Ready;

    // 从没占用过任何全局行（未注册就移交、或注册中途回滚留下的空快照）⇒ ①~④ 全是空转，
    // 同样不需要证据。少了这一条，空载荷记录会因为「没有池」被永久挂住，把 R4-b 的
    // 「什么都没持有 ⇒ 一次推进到底」语义也一起锁死。
    if (!record.payload.HasPoolResources()) return GeometryRetireGate::Ready;

    if (nullptr == record.pool)         return GeometryRetireGate::PoolMissing;
    if (record.PoolGenerationMismatch(record.pool)) return GeometryRetireGate::PoolStale;

    // 静默凭据必须**成对**：准入已关 且 退休已开（口径与 Geometry 析构判据一致）。
    // 两位默认都是开的 ⇒ 单看退休位等于没证据（F1 的老路）：运行时（准入仍开）退休
    // 一条活动记录，行号随时可能被新生成的实例重新写入，归还就等于把仍在读的段放出去。
    // 真正的静默点只在 GraphicsContext 关闭序列里出现（CloseAdmissions → SetGPURetireOpen）。
    const bool silent = !record.pool->AreAdmissionsOpen() && record.pool->IsGPURetireOpen();

    if (silent)                         return GeometryRetireGate::Ready;

    // S3（rh7-open-geometry-gate）凭据通道：受理时拿到了**不可变提交凭据**的记录，
    // 由判定器给出的完成证明裁决，与全局门禁标志无关。放在成对静默之后（关闭期静默是更强的
    // 证据，先到先用），放在运行期水位之前（水位是纯序号量，不能与凭据混用 —— S1 三类反例）。
    // 无凭据的记录跳过本支，行为与 S1/S2 逐字一致。
    if (record.credential.IsValid())
        return GeometryRetireCredentialGate(record.credential, record.credential_proven);

    // R5-c 运行期证据：记录带**有限**阈值，且队列已证明完成到该阈值之后。
    // 阈值是「引用归零那一刻的提交数 + 宽限」，因此它覆盖了最后一个可能引用本几何体的帧；
    // pin 行的阈值是 UINT64_MAX，任何有限水印都追不平 ⇒ 运行期永远收不到它们（安全侧不变）。
    if (GeometryRetireEpochProven(record.ready_epoch, proven_completed_epoch))
        return GeometryRetireGate::Ready;

    return GeometryRetireGate::PoolRetireClosed;
}

const char * GeometryRetireGateName(GeometryRetireGate gate)
{
    switch (gate)
    {
    case GeometryRetireGate::Ready:            return "ready";
    case GeometryRetireGate::PoolMissing:      return "pool_missing";
    case GeometryRetireGate::PoolRetireClosed: return "pool_retire_closed";
    case GeometryRetireGate::BorrowHeld:       return "borrow_held";
    default:                                   return "pool_stale";
    }
}

// 单段归还：幂等 + 「没有这一段」视作已完成。
// 置位规则：只有池真的返回 true（归还已受理，闸门关闭时=转 pin）才置位；
// 失败则保持原位，下一轮重试时已成功段不会重复归还。
static bool ReleaseOneRange(GeometryRetireRecord &record,
                            ::hgl::scene::GlobalSSBOType type,
                            uint32_t first,
                            uint32_t count,
                            uint32_t bit,
                            const char *tag)
{
    if (record.HasBit(bit))
        return true;

    if (0 == count || kGeometryRetireInvalidRow == first)
    {
        record.SetBit(bit);                       //本就没有这一段：直接记为完成
        return true;
    }

    if (nullptr == record.pool)
    {
        GLogError(u8"[GeometryRetire] %s 归还失败：注册表为空（first=%u count=%u）",
                  tag, first, count);
        return false;
    }

    // 阈值随记录一起下传（R5-c）：泵放行 ⓪ 的判据与池回收这一段的判据必须是同一个数，
    // 否则「泵以为还完了、池却按另一套标准又挂一轮」会出现无法解释的行滞留。
    if (!record.pool->ReleaseRowRange(type, first, count, record.ready_epoch))
    {
        GLogError(u8"[GeometryRetire] %s 归还失败：first=%u count=%u（保持 pin 等待重试）",
                  tag, first, count);
        return false;
    }

    record.SetBit(bit);
    return true;
}

bool GeometryRetireClearBaseRow(GeometryRetireRecord &record)
{
    if (record.HasBit(RB_BASE_ROW_CLEARED))
        return true;

    if (0 == record.payload.geometry_id)
    {
        record.SetBit(RB_BASE_ROW_CLEARED);       //从未占用行号 ⇒ 没有基行
        return true;
    }

    if (nullptr == record.pool)
    {
        GLogError(u8"[GeometryRetire] 基行清零失败：注册表为空（geometry_id=%u）",
                  record.payload.geometry_id);
        return false;
    }

    // 与 ~Geometry() 同一口径：行号在池里已不 Active（池被 Reset）⇒ 基行不再属于本记录，
    // 空转即可；否则写全零行会让生成内核把本几何当成「无 DAG」而不是读脏基址。
    if (!record.pool->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, record.payload.geometry_id))
    {
        record.SetBit(RB_BASE_ROW_CLEARED);
        return true;
    }

    if (!Geometry::ClearRetiredClusterBaseRow(record.pool, record.payload.geometry_id))
        return false;                             //失败日志在清零函数内

    record.SetBit(RB_BASE_ROW_CLEARED);
    return true;
}

bool GeometryRetireReleaseRanges(GeometryRetireRecord &record)
{
    if (!record.HasBit(RB_BASE_ROW_CLEARED))
        return false;                             //顺序保证：基行没清零前一段都不还

    const GeometryRetirePayload &p = record.payload;

    bool ok = true;

    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::ClusterMetaPool,
                         p.cluster_meta_offset, p.cluster_meta_count,
                         RB_CLUSTER_META, "cluster_meta") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::ClusterDescriptorPool,
                         p.cluster_descriptor_offset, p.cluster_descriptor_count,
                         RB_CLUSTER_DESCRIPTOR, "cluster_descriptor") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::ClusterBoundsPool,
                         p.cluster_bounds_offset, p.cluster_bounds_count,
                         RB_CLUSTER_BOUNDS, "cluster_bounds") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::ClusterGroupPool,
                         p.cluster_group_offset, p.cluster_group_count,
                         RB_CLUSTER_GROUP, "cluster_group") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::ClusterMemberPool,
                         p.cluster_member_offset, p.cluster_member_count,
                         RB_CLUSTER_MEMBER, "cluster_member") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::ClusterLeafIdPool,
                         p.cluster_leaf_id_offset, p.cluster_leaf_count,
                         RB_CLUSTER_LEAF, "cluster_leaf") && ok;

    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::MeshletDescriptorPool,
                         p.meshlet_descriptor_offset, p.meshlet_descriptor_count,
                         RB_MESHLET_DESCRIPTOR, "meshlet_descriptor") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::MeshletBoundsPool,
                         p.meshlet_bounds_offset, p.meshlet_bounds_count,
                         RB_MESHLET_BOUNDS, "meshlet_bounds") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::MeshletVertexPool,
                         p.meshlet_vertex_offset, p.meshlet_vertex_count,
                         RB_MESHLET_VERTEX, "meshlet_vertex") && ok;
    ok = ReleaseOneRange(record, ::hgl::scene::GlobalSSBOType::MeshletTrianglePool,
                         p.meshlet_triangle_offset, p.meshlet_triangle_count,
                         RB_MESHLET_TRIANGLE, "meshlet_triangle") && ok;

    return ok;
}

bool GeometryRetireReleaseID(GeometryRetireRecord &record)
{
    if (!record.HasBit(RB_BASE_ROW_CLEARED | RB_CLUSTER_ALL | RB_MESHLET_ALL))
        return false;                             //基行或某段还没归还 ⇒ ID 绝不能先还

    if (record.HasBit(RB_GEOMETRY_ID))
        return true;

    if (0 == record.payload.geometry_id)
    {
        record.SetBit(RB_GEOMETRY_ID);
        return true;
    }

    if (nullptr == record.pool)
    {
        GLogError(u8"[GeometryRetire] 行号归还失败：注册表为空（geometry_id=%u）",
                  record.payload.geometry_id);
        return false;
    }

    if (record.pool->IsActive(::hgl::scene::GlobalSSBOType::MeshDrawParams, record.payload.geometry_id)
     && !record.pool->ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, record.payload.geometry_id,
                                record.ready_epoch))
    {
        GLogError(u8"[GeometryRetire] MeshDrawParams 行号归还失败：geometry_id=%u",
                  record.payload.geometry_id);
        return false;
    }

    record.SetBit(RB_GEOMETRY_ID);
    return true;
}

bool GeometryRetireFinish(GeometryRetireRecord &record)
{
    if (record.identity_deferred)
        return false;                             //借用者还指着这两个对象 ⇒ 谁都不许销毁

    if (!record.HasBit(RB_POOL_RELEASED_ALL))
        return false;                             //还有池资源没归还 ⇒ 对象不能先销毁

    if (!record.HasBit(RB_GEOMETRY_DELETED))
    {
        if (record.geometry)
        {
            // 只有从 Closing 走完归还的几何体才需要转 Retired；未发布就移交的几何体
            // （注册中途回滚）状态仍是 Unpublished，此时改状态会假报「已退休」。
            if (GeometryState::Closing == record.geometry->GetGeometryState())
                record.geometry->MarkGeometryRetired();

            GeometryFactoryInternal::Destroy(record.geometry);
            record.geometry = nullptr;
        }
        record.SetBit(RB_GEOMETRY_DELETED);
    }

    if (!record.HasBit(RB_ASSET_DETACHED))
    {
        if (record.asset)
        {
            delete record.asset;
            record.asset = nullptr;
        }
        record.SetBit(RB_ASSET_DETACHED);
    }

    return true;
}

bool GeometryRetireAdvance(GeometryRetireRecord &record,
                           GeometryRetireGate *out_gate,
                           const uint64_t proven_completed_epoch)
{
    ++record.pump_attempts;

    const GeometryRetireGate gate = GeometryRetireProbeGate(record, proven_completed_epoch);

    record.last_gate = static_cast<uint8_t>(gate);

    if (nullptr != out_gate)
        *out_gate = gate;

    // ⓪不过 ⇒ 一个字节都不归还。行号可能属于上一个注册表实例，写下去比泄漏严重得多。
    if (GeometryRetireGate::Ready != gate)
        return false;

    const uint32_t before = record.released_bits;

    // 严格按 ①→②③→④→⑤⑥ 推进：任一步失败就停下，不做跳步。
    // 跳步会让「已归还的段」与「仍被 GPU 引用的段」混在同一条记录里，无法描述也无法重试。
    if (!GeometryRetireClearBaseRow(record))   return record.released_bits != before;
    if (!GeometryRetireReleaseRanges(record))  return record.released_bits != before;
    if (!GeometryRetireReleaseID(record))      return record.released_bits != before;
    if (!GeometryRetireFinish(record))         return record.released_bits != before;

    return true;
}

}//namespace hgl::scene
