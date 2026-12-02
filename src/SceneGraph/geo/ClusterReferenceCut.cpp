#include<hgl/graph/geo/ClusterReferenceCut.h>

#include <algorithm>

namespace hgl::graph{

namespace
{
    constexpr uint32_t kNoClusterGroup = 0xFFFFFFFFu;

    float GroupError(const ClusterGeometryData &clusters, const uint32_t group)
    {
        if (group >= uint32_t(clusters.groups.GetCount()))
            return 0.0f;
        return clusters.groups[int(group)].error_ext.x;
    }
}//namespace

bool IsClusterSelectedAtThreshold(const ClusterGeometryData &clusters,
                                  const uint32_t cluster_index, const float threshold)
{
    if (cluster_index >= uint32_t(clusters.metas.GetCount()))
        return false;

    const ssbo::ClusterMetaRow &meta = clusters.metas[int(cluster_index)];

    // 本 cluster 所属的组还在预算外（需要更细的表示）
    if (!(GroupError(clusters, meta.owner_group) > threshold))
        return false;

    // 它所要替代的那个粗层表示在预算内（否则应当继续细化）
    if (meta.refined_group != kNoClusterGroup
        && !(GroupError(clusters, meta.refined_group) <= threshold))
        return false;

    return true;
}

ClusterAbiResult BuildClusterReferenceCut(const ClusterGeometryData &clusters,
                                          const float threshold,
                                          const ssbo::ClusterWorkItem &work_item,
                                          const uint32_t capacity,
                                          ssbo::ClusterSelectedRow *rows,
                                          ClusterCutStats &stats)
{
    ClusterAbiResult result;
    stats = ClusterCutStats{};

    if (clusters.IsEmpty())
    {
        result.error = "几何没有 Cluster DAG";
        return result;
    }

    const uint32_t cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
    if (cluster_count > work_item.cluster_count)
    {
        result.error = "WorkItem 的 cluster 段小于几何的 cluster 数";
        return result;
    }

    // 第一遍只计数：容量不足时**一行都不写**（全有或全无），避免调用方拿到半张 cut。
    uint32_t count = 0;
    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        if (!IsClusterSelectedAtThreshold(clusters, c, threshold))
            continue;

        if (count >= capacity || !rows)
        {
            stats = ClusterCutStats{};
            result.error = "选中集合超过容量";
            return result;
        }
        ++count;
    }

    // 第二遍落行（按 cluster ID 升序，与 ID 判等口径一致）
    uint32_t written = 0;
    for (uint32_t c = 0; c < cluster_count; ++c)
    {
        if (!IsClusterSelectedAtThreshold(clusters, c, threshold))
            continue;

        const ssbo::MeshletDescriptorRow &desc = clusters.descriptors[int(c)];

        ssbo::ClusterSelectedRow &row = rows[written];
        row.instance_row = work_item.instance_row;
        row.part_row = work_item.part_row;
        row.cluster_index = c;
        // 局部 cluster ID → 池内绝对描述符行（唯一合法映射，C2 单测已钉住）
        row.descriptor_row = work_item.descriptor_first + c;
        ++written;

        stats.selected_triangles += (desc.packed_counts >> 8) & 0xFFu;
        if (clusters.metas[int(c)].refined_group == kNoClusterGroup)
            ++stats.leaf_selected;
        else
            ++stats.coarse_selected;

        const uint32_t depth = clusters.metas[int(c)].depth_flags & 0xFFu;
        if (depth > stats.max_depth)
            stats.max_depth = depth;
    }

    stats.selected_clusters = written;
    result.ok = true;
    return result;
}

ClusterAbiResult VerifyClusterReferenceCut(const ClusterGeometryData &clusters,
                                           const float threshold,
                                           const ssbo::ClusterWorkItem &work_item,
                                           const ssbo::ClusterSelectedRow *rows,
                                           const uint32_t count)
{
    ClusterAbiResult result;

    if (count != 0 && !rows)
    {
        result.error = "rows 为空但 count 非 0";
        return result;
    }

    uint32_t previous = 0;
    for (uint32_t i = 0; i < count; ++i)
    {
        const ssbo::ClusterSelectedRow &row = rows[i];

        if (i != 0 && row.cluster_index <= previous)
        {
            result.error = "选中集合未按 cluster ID 严格升序（或含重复）";
            return result;
        }
        previous = row.cluster_index;

        if (!IsClusterSelectedAtThreshold(clusters, row.cluster_index, threshold))
        {
            result.error = "选中项不满足单条判据";
            return result;
        }

        const ClusterAbiResult mapped = CheckClusterItemMapping(work_item, row);
        if (!mapped.ok)
        {
            result.error = mapped.error;
            return result;
        }
    }

    result.ok = true;
    return result;
}

ClusterCutParityReport CompareClusterCutSets(const ssbo::ClusterSelectedRow *gpu_rows,
                                            const uint32_t gpu_count,
                                            const ssbo::ClusterSelectedRow *reference_rows,
                                            const uint32_t reference_count)
{
    ClusterCutParityReport report;

    if ((gpu_count != 0 && !gpu_rows) || (reference_count != 0 && !reference_rows))
        return report;   // 指针与计数不匹配：equal 保持 false

    // 键 = (instance_row, part_row, cluster_index)，打包成 64+32 位比较键。
    struct Key
    {
        uint32_t instance_row;
        uint32_t part_row;
        uint32_t cluster_index;
        uint32_t descriptor_row;
    };

    auto key_of = [](const ssbo::ClusterSelectedRow &row) -> Key
    {
        return Key{ row.instance_row, row.part_row, row.cluster_index, row.descriptor_row };
    };

    auto less = [](const Key &a, const Key &b)
    {
        if (a.instance_row != b.instance_row) return a.instance_row < b.instance_row;
        if (a.part_row != b.part_row) return a.part_row < b.part_row;
        return a.cluster_index < b.cluster_index;
    };

    hgl::ValueArray<Key> gpu;
    hgl::ValueArray<Key> reference;
    gpu.Resize(int(gpu_count));
    reference.Resize(int(reference_count));
    for (uint32_t i = 0; i < gpu_count; ++i)
        gpu[int(i)] = key_of(gpu_rows[i]);
    for (uint32_t i = 0; i < reference_count; ++i)
        reference[int(i)] = key_of(reference_rows[i]);

    std::sort(gpu.GetData(), gpu.GetData() + gpu_count, less);
    std::sort(reference.GetData(), reference.GetData() + reference_count, less);

    uint32_t gi = 0;
    uint32_t ri = 0;
    while (gi < gpu_count || ri < reference_count)
    {
        const bool take_ref = (gi >= gpu_count)
            || (ri < reference_count && less(reference[int(ri)], gpu[int(gi)]));
        const bool take_gpu = (ri >= reference_count)
            || (gi < gpu_count && less(gpu[int(gi)], reference[int(ri)]));

        if (take_ref)
        {
            ++report.missing;
            ++ri;
            continue;
        }
        if (take_gpu)
        {
            ++report.extra;
            ++gi;
            continue;
        }

        // 同一个 (instance_row, part_row, cluster_index)：再比描述符行
        const Key &g = gpu[int(gi)];
        const Key &r = reference[int(ri)];
        if (g.descriptor_row != r.descriptor_row)
            ++report.descriptor_mismatch;
        ++gi;
        ++ri;
    }

    report.equal = report.missing == 0 && report.extra == 0
        && report.descriptor_mismatch == 0;
    return report;
}

}//namespace hgl::graph
