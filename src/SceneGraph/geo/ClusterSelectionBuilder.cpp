#include<hgl/graph/geo/ClusterSelectionBuilder.h>

namespace hgl::graph{

namespace
{
    constexpr uint32_t kKnownClusterWorkItemFlags = ssbo::kClusterWorkItemFlagHasLod
        | ssbo::kClusterWorkItemFlagOrtho;
}//namespace

ClusterAbiResult BuildClusterWorkItem(const ClusterGeometryData &clusters,
                                      const ClusterGeometryPoolRows &rows,
                                      const ClusterPoolRanges &pools,
                                      const ClusterWorkItemRequest &req,
                                      ssbo::ClusterWorkItem &out)
{
    ClusterAbiResult result;

    if (clusters.IsEmpty())
    {
        result.error = "几何没有 Cluster DAG（叶发布路径继续用 MeshletWorkItem）";
        return result;
    }

    const uint32_t cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
    const uint32_t group_count = static_cast<uint32_t>(clusters.groups.GetCount());
    if (cluster_count == 0 || group_count == 0)
    {
        result.error = "cluster/group 数为 0";
        return result;
    }

    if (req.flags & ~kKnownClusterWorkItemFlags)
    {
        result.error = "WorkItem flags 含未知位";
        return result;
    }

    if (uint64_t(rows.cluster_meta_base) + cluster_count > pools.meta_capacity)
    {
        result.error = "cluster_meta 区间越出池容量";
        return result;
    }
    if (uint64_t(rows.cluster_descriptor_base) + cluster_count > pools.descriptor_capacity)
    {
        result.error = "cluster_descriptor 区间越出池容量";
        return result;
    }
    if (uint64_t(rows.cluster_group_base) + group_count > pools.group_capacity)
    {
        result.error = "cluster_group 区间越出池容量";
        return result;
    }

    out.instance_row = req.instance_row;
    out.part_row = req.part_row;
    out.geometry_id = req.geometry_id;
    out.cluster_first = rows.cluster_meta_base;
    out.cluster_count = cluster_count;
    out.material_variant = req.material_variant;
    out.flags = req.flags;
    out.entity_index = req.entity_index;
    out.group_first = rows.cluster_group_base;
    out.group_count = group_count;
    out.view_error_scale = req.view_error_scale;
    out.descriptor_first = rows.cluster_descriptor_base;

    result.ok = true;
    return result;
}

ClusterAbiResult CheckClusterItemMapping(const ssbo::ClusterWorkItem &work_item,
                                         const ssbo::ClusterSelectedRow &row)
{
    ClusterAbiResult result;

    if (row.instance_row != work_item.instance_row || row.part_row != work_item.part_row)
    {
        result.error = "项的实例/部件与 WorkItem 不一致";
        return result;
    }

    if (row.cluster_index >= work_item.cluster_count)
    {
        result.error = "cluster_index 越出 WorkItem 的 cluster 段";
        return result;
    }

    if (uint64_t(work_item.descriptor_first) + row.cluster_index != row.descriptor_row)
    {
        result.error = "descriptor_row != descriptor_first + cluster_index";
        return result;
    }

    result.ok = true;
    return result;
}

bool CheckClusterItemMapping(const ssbo::ClusterWorkItem &work_item,
                             const ssbo::ClusterVisibleRow &row,
                             ClusterAbiResult &result)
{
    ssbo::ClusterSelectedRow same;
    same.instance_row = row.instance_row;
    same.part_row = row.part_row;
    same.cluster_index = row.cluster_index;
    same.descriptor_row = row.descriptor_row;

    result = CheckClusterItemMapping(work_item, same);
    return result.ok;
}

bool AppendClusterSelected(ssbo::ClusterSelectionHeader &header,
                           ssbo::ClusterSelectedRow *rows, const uint32_t capacity,
                           const ssbo::ClusterSelectedRow &row)
{
    if (!rows || header.selected_count >= capacity)
    {
        header.overflow_flags |= ssbo::kClusterOverflowSelected;
        return false;
    }

    rows[header.selected_count] = row;
    ++header.selected_count;
    return true;
}

bool AppendClusterVisible(ssbo::ClusterSelectionHeader &header,
                          ssbo::ClusterVisibleRow *rows, const uint32_t capacity,
                          const ssbo::ClusterVisibleRow &row)
{
    if (!rows || header.visible_count >= capacity)
    {
        header.overflow_flags |= ssbo::kClusterOverflowVisible;
        return false;
    }

    rows[header.visible_count] = row;
    ++header.visible_count;
    return true;
}

bool FinalizeClusterSelectionHeader(ssbo::ClusterSelectionHeader &header,
                                    const uint32_t selected_capacity,
                                    const uint32_t visible_capacity,
                                    const uint32_t work_item_capacity)
{
    if (header.selected_count > selected_capacity)
        header.overflow_flags |= ssbo::kClusterOverflowSelected;
    if (header.visible_count > visible_capacity)
        header.overflow_flags |= ssbo::kClusterOverflowVisible;
    if (header.work_item_count > work_item_capacity)
        header.overflow_flags |= ssbo::kClusterOverflowWorkItem;

    if (header.overflow_flags != 0)
    {
        // 溢出批次不得进入 Ready（整批作废，plan §9.1）
        header.stage = ssbo::kClusterStageVisibleDone;
        return false;
    }

    if (header.visible_count > header.selected_count)
    {
        // 可见集必然是选中集的子集：超出说明 cut/压紧写坏，同样不提交。
        header.overflow_flags |= ssbo::kClusterOverflowVisible;
        header.stage = ssbo::kClusterStageVisibleDone;
        return false;
    }

    header.stage = ssbo::kClusterStageReady;
    return true;
}

}//namespace hgl::graph
