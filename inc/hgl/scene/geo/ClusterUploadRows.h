#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/geo/MeshletGeometryData.h>
#include <hgl/type/ValueArray.h>

#include <cstdint>

/**
* 阶段 C1：Cluster DAG 全量表上传前的**纯数据变换**（不接触设备，可单测）。
* 见 doc/meshlet-lod-build-contract.md §4 与 plan §0.12b C1。
*
* 输入 = 加载期 `clusters.descriptors`（全量，bounds_index == cluster ID，Geometry-local），
* 输出 = 池内行（vertex/triangle 换成本次申请的池基址，bounds_index 换成 ClusterBoundsPool 行号）。
*
* 两条不变量在这里硬拒（而不是让 GPU 侧静默读错行）：
*   1. 输入行的 `bounds_index` 必须等于它的行号（行号 = 稳定 cluster ID 的唯一真源）；
*   2. 每个 cluster 的顶点/三角形区间必须落在本次申请的池区间内。
*/
namespace hgl::scene
{
    struct ClusterUploadRowsResult
    {
        bool ok = false;
        /// 失败原因（仅用于日志；成功时为空）。指向静态字符串，不需要释放。
        const char *error = nullptr;
    };

    /// 生成全量描述符上传行（`out` 会被 Resize 到 clusters 的 cluster 数）。
    ClusterUploadRowsResult BuildClusterUploadDescriptors(
        const ClusterGeometryData &clusters,
        uint32_t mesh_vertex_base, uint32_t mesh_vertex_count,
        uint32_t mesh_triangle_base, uint32_t mesh_triangle_count,
        uint32_t cluster_bounds_base,
        hgl::ValueArray<ssbo::MeshletDescriptorRow> &out);
}//namespace hgl::scene
