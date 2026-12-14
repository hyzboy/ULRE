#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/geo/MeshletGeometryData.h>
#include <hgl/scene/ssbo/ClusterSelectionRows.h>
#include <hgl/scene/ssbo/ClusterWorkItem.h>

#include <cstdint>

/**
* 阶段 C2：ClusterWorkItem / Selected / Visible 的**纯 CPU 构造与校验**（不接触设备，可单测）。
* 见 doc/meshlet-lod-build-contract.md §4.3。
*
* C3 的参考 cut 与 oracle 对拍都用这里：先按几何与池区间造出 WorkItem，再按 ID 追加
* Selected/Visible 行；任何越界一律返回 false + 错误串，不做静默夹紧。
*/
namespace hgl::scene
{
    /// 三个 cluster 池的容量（用于越界自证；来源 = GlobalSSBOBufferRegistry 的配置表）。
    struct ClusterPoolRanges
    {
        uint32_t meta_capacity = 0;
        uint32_t descriptor_capacity = 0;
        uint32_t group_capacity = 0;
    };

    /// 造 WorkItem 的输入（来源 = 本批的实例/部件/几何身份）。
    struct ClusterWorkItemRequest
    {
        uint32_t instance_row = 0;
        uint32_t part_row = 0;
        uint32_t geometry_id = 0;
        uint32_t material_variant = 0;
        uint32_t entity_index = 0;
        uint32_t view_error_scale = 0;
        uint32_t flags = 0;
    };

    struct ClusterAbiResult
    {
        bool ok = false;
        const char *error = nullptr;  ///< 静态字符串，不需要释放
    };

    /// 本 part 的 cluster 段在三个池里的**绝对基址**（来自 VKGeometry 的 C1 上传结果）。
    struct ClusterGeometryPoolRows
    {
        uint32_t cluster_meta_base = 0;
        uint32_t cluster_descriptor_base = 0;
        uint32_t cluster_group_base = 0;
    };

    /// 造一行 WorkItem。硬拒：无 DAG、cluster 数为 0、三段区间越出池容量、未知 flags 位。
    ClusterAbiResult BuildClusterWorkItem(const ClusterGeometryData &clusters,
                                         const ClusterGeometryPoolRows &rows,
                                         const ClusterPoolRanges &pools,
                                         const ClusterWorkItemRequest &req,
                                         ssbo::ClusterWorkItem &out);

    /// Selected/Visible 行的唯一合法映射：descriptor_row == work_item.descriptor_first + cluster_index，
    /// 且 cluster_index < work_item.cluster_count、instance/part 与 work item 一致。
    ClusterAbiResult CheckClusterItemMapping(const ssbo::ClusterWorkItem &work_item,
                                             const ssbo::ClusterSelectedRow &row);

    bool CheckClusterItemMapping(const ssbo::ClusterWorkItem &work_item,
                                 const ssbo::ClusterVisibleRow &row,
                                 ClusterAbiResult &result);

    /// 追加到 Selected 表：`header.selected_count` 是下一个空位。
    /// 越界 ⇒ 置 `kClusterOverflowSelected` 并返回 false（**不写入**，绝不部分写）。
    bool AppendClusterSelected(ssbo::ClusterSelectionHeader &header,
                               ssbo::ClusterSelectedRow *rows, uint32_t capacity,
                               const ssbo::ClusterSelectedRow &row);

    /// 追加到 Visible 表（语义同上，溢出位 = `kClusterOverflowVisible`）。
    bool AppendClusterVisible(ssbo::ClusterSelectionHeader &header,
                              ssbo::ClusterVisibleRow *rows, uint32_t capacity,
                              const ssbo::ClusterVisibleRow &row);

    /// 溢出位 → 阶段推进：有溢出则不推进到 Ready（整批作废）。
    /// 返回是否可提交（= 无溢出且 planned 计数与容量一致）。
    bool FinalizeClusterSelectionHeader(ssbo::ClusterSelectionHeader &header,
                                        uint32_t selected_capacity, uint32_t visible_capacity,
                                        uint32_t work_item_capacity);
}//namespace hgl::scene
