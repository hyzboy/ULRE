#include<hgl/graph/asset/GeometryRetirement.h>
#include<hgl/graph/asset/GeometryAsset.h>
#include<hgl/graph/module/GlobalSSBOBufferRegistry.h>

namespace hgl::graph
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

// 单段归还：幂等 + 「没有这一段」视作已完成。
// 置位规则：只有池真的返回 true（归还已受理，闸门关闭时=转 pin）才置位；
// 失败则保持原位，下一轮重试时已成功段不会重复归还。
static bool ReleaseOneRange(GeometryRetireRecord &record,
                            GlobalSSBOType type,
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

    if (!record.pool->ReleaseRowRange(type, first, count))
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
    if (!record.pool->IsActive(GlobalSSBOType::MeshDrawParams, record.payload.geometry_id))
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

    ok = ReleaseOneRange(record, GlobalSSBOType::ClusterMetaPool,
                         p.cluster_meta_offset, p.cluster_meta_count,
                         RB_CLUSTER_META, "cluster_meta") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::ClusterDescriptorPool,
                         p.cluster_descriptor_offset, p.cluster_descriptor_count,
                         RB_CLUSTER_DESCRIPTOR, "cluster_descriptor") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::ClusterBoundsPool,
                         p.cluster_bounds_offset, p.cluster_bounds_count,
                         RB_CLUSTER_BOUNDS, "cluster_bounds") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::ClusterGroupPool,
                         p.cluster_group_offset, p.cluster_group_count,
                         RB_CLUSTER_GROUP, "cluster_group") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::ClusterMemberPool,
                         p.cluster_member_offset, p.cluster_member_count,
                         RB_CLUSTER_MEMBER, "cluster_member") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::ClusterLeafIdPool,
                         p.cluster_leaf_id_offset, p.cluster_leaf_count,
                         RB_CLUSTER_LEAF, "cluster_leaf") && ok;

    ok = ReleaseOneRange(record, GlobalSSBOType::MeshletDescriptorPool,
                         p.meshlet_descriptor_offset, p.meshlet_descriptor_count,
                         RB_MESHLET_DESCRIPTOR, "meshlet_descriptor") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::MeshletBoundsPool,
                         p.meshlet_bounds_offset, p.meshlet_bounds_count,
                         RB_MESHLET_BOUNDS, "meshlet_bounds") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::MeshletVertexPool,
                         p.meshlet_vertex_offset, p.meshlet_vertex_count,
                         RB_MESHLET_VERTEX, "meshlet_vertex") && ok;
    ok = ReleaseOneRange(record, GlobalSSBOType::MeshletTrianglePool,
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

    if (record.pool->IsActive(GlobalSSBOType::MeshDrawParams, record.payload.geometry_id)
     && !record.pool->ReleaseID(record.payload.geometry_id))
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

            delete record.geometry;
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

bool GeometryRetireAdvance(GeometryRetireRecord &record)
{
    const uint32_t before = record.released_bits;

    // 严格按 ①→②③→④→⑤⑥ 推进：任一步失败就停下，不做跳步。
    // 跳步会让「已归还的段」与「仍被 GPU 引用的段」混在同一条记录里，无法描述也无法重试。
    if (!GeometryRetireClearBaseRow(record))   return record.released_bits != before;
    if (!GeometryRetireReleaseRanges(record))  return record.released_bits != before;
    if (!GeometryRetireReleaseID(record))      return record.released_bits != before;
    if (!GeometryRetireFinish(record))         return record.released_bits != before;

    return true;
}

}//namespace hgl::graph
