#pragma once

#include <hgl/graph/geo/MeshletGeometryData.h>
#include <hgl/graph/geo/ClusterSelectionBuilder.h>
#include <hgl/graph/ssbo/ClusterSelectionRows.h>
#include <hgl/graph/ssbo/ClusterWorkItem.h>

#include <cstdint>

/**
* 阶段 C3（参考 cut，CPU 侧）：按 contract §4 的**唯一选择规则**从 DAG 里选出本视图的 cluster 集。
*
*   selected(x) ⇔ groups[owner_group(x)].error > T
*                 ∧ (refined_group(x) == none ∨ groups[refined_group(x)].error <= T)
*
* 该规则是 GPU compute cut（C3b）的对拍基线：同一 T 下两侧的选中集合必须**逐 ID 相等**
* （contract §6.18：不依赖任何追加顺序），因此这里输出**按 cluster ID 升序**，
* 且每个选中项都过 `CheckClusterItemMapping`（`descriptor_row == descriptor_first + cluster_index`）。
*
* 与 C2 的 ABI 完全一致：本函数只负责「填 Selected + 统计」，不写 Visible、不碰设备。
*/
namespace hgl::graph
{
    /// 参考 cut 的统计（对拍与报告用）
    struct ClusterCutStats
    {
        uint32_t selected_clusters = 0;   ///< 选中 cluster 数
        uint32_t selected_triangles = 0;  ///< 选中集合的三角形总数（= 该 cut 的绘制量）
        uint32_t leaf_selected = 0;       ///< 其中 refines == none（叶）的数量
        uint32_t coarse_selected = 0;     ///< 其中粗层数量
        uint32_t max_depth = 0;           ///< 选中集合里出现过的最大深度
    };

    /// 单条选中判据（`T` = 世界误差阈值，与报告里的 `thr=` 同一单位）。
    bool IsClusterSelectedAtThreshold(const ClusterGeometryData &clusters,
                                     uint32_t cluster_index, float threshold);

    /// 生成参考 cut：结果写入 `rows[0..selected_clusters)`（按 cluster ID 升序）。
    /// `work_item` 提供身份与池基址（`descriptor_row = descriptor_first + cluster_index`）。
    /// 容量不足 ⇒ 不写入任何行、返回 false（`error` = "选中集合超过容量"）。
    ClusterAbiResult BuildClusterReferenceCut(const ClusterGeometryData &clusters,
                                             float threshold,
                                             const ssbo::ClusterWorkItem &work_item,
                                             uint32_t capacity,
                                             ssbo::ClusterSelectedRow *rows,
                                             ClusterCutStats &stats);

    /// 参考 cut 的**合法性自证**（C3 的第二半）：每个选中项都满足单条判据，
    /// 且 ID 严格升序、无重复、每个 descriptor_row 映射正确。
    ClusterAbiResult VerifyClusterReferenceCut(const ClusterGeometryData &clusters,
                                              float threshold,
                                              const ssbo::ClusterWorkItem &work_item,
                                              const ssbo::ClusterSelectedRow *rows,
                                              uint32_t count);

    /// GPU 侧（C3b）与 CPU 参考 cut 的对拍报告。
    ///
    /// 判据 = **集合相等**，不看追加顺序（contract §6.18：GPU 侧靠 atomicAdd 追加，
    /// 顺序天然不稳定，用顺序判失败会随机假红）。
    struct ClusterCutParityReport
    {
        bool equal = false;              ///< 两个集合完全一致
        uint32_t missing = 0;            ///< 参考集有、GPU 集没有的项
        uint32_t extra = 0;              ///< GPU 集多出来的项
        uint32_t descriptor_mismatch = 0;///< 同一 cluster ID 但 descriptor_row 不同
    };

    /// 对拍两个 cut（按 (instance_row, part_row, cluster_index) 三元组建键；两侧各自内部排序）。
    ClusterCutParityReport CompareClusterCutSets(const ssbo::ClusterSelectedRow *gpu_rows,
                                                uint32_t gpu_count,
                                                const ssbo::ClusterSelectedRow *reference_rows,
                                                uint32_t reference_count);
}//namespace hgl::graph
