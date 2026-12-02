#pragma once

#include <hgl/graph/ssbo/ClusterRows.h>
#include <hgl/graph/ssbo/MeshletRows.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::graph
{
    /**
    * Cluster DAG（Meshlet LOD）的 CPU 侧全量数据，来自 Geometry v2 的 cluster_* 段。
    * 见 doc/meshlet-lod-build-contract.md §3/§6。
    *
    * 阶段 B 只做「读取 + 强制校验」，不上传、不参与剔除与绘制：
    * descriptors/bounds 仍只发布叶 cluster 子集，渲染结果与 v1 完全一致。
    * metas 与 bounds 平行索引（覆盖**全部** cluster，含各 LOD 层），
    * 阶段 C/D 再把 group/member 表上传为 GPU 表并改为发布全量 cluster。
    */
    struct ClusterGeometryData
    {
        hgl::ValueArray<ssbo::ClusterMetaRow> metas;     // 与 bounds 平行，覆盖全部 cluster
        hgl::ValueArray<ssbo::MeshletBoundsRow> bounds;   // 全部 cluster 的可见性 bounds（含累计误差）
        hgl::ValueArray<ssbo::ClusterGroupRow> groups;    // 每 group 一行（terminal 组 error = FLT_MAX）
        hgl::ValueArray<ssbo::ClusterMemberRow> members;  // cluster 下标的划分表
        hgl::ValueArray<ssbo::ClusterMemberRow> leaf_ids; // 叶 cluster 下标（升序）
        uint32_t max_depth = 0;

        void Clear()
        {
            metas.ClearAndDeallocate();
            bounds.ClearAndDeallocate();
            groups.ClearAndDeallocate();
            members.ClearAndDeallocate();
            leaf_ids.ClearAndDeallocate();
            max_depth = 0;
        }

        bool IsEmpty() const { return metas.IsEmpty(); }

        bool IsValid() const
        {
            return metas.GetCount() > 0
                && metas.GetCount() == bounds.GetCount()
                && groups.GetCount() > 0
                && members.GetCount() >= groups.GetCount()
                && leaf_ids.GetCount() > 0;
        }
    };

    struct MeshletGeometryData
    {
        hgl::ValueArray<ssbo::MeshletDescriptorRow> descriptors;
        hgl::ValueArray<ssbo::MeshletBoundsRow> bounds;
        hgl::ValueArray<ssbo::MeshletVertexRow> vertices;
        hgl::ValueArray<ssbo::MeshletTriangleRow> triangles;

        // 仅 Geometry v2 填充；v1（或无 meshlet 的几何）为空。
        ClusterGeometryData clusters;

        bool HasClusterDag() const { return !clusters.IsEmpty(); }

        void Clear()
        {
            descriptors.Clear();
            bounds.Clear();
            vertices.Clear();
            triangles.Clear();
            clusters.Clear();
        }

        bool IsValid() const
        {
            return descriptors.GetCount() > 0
                && descriptors.GetCount() == bounds.GetCount()
                && vertices.GetCount() > 0
                && triangles.GetCount() > 0;
        }
    };

    // Indices are geometry-local, not shared-buffer offsets. Invalid input clears out and returns false.
    bool BuildMeshletGeometryData(const float *positions,
                                  uint32_t vertex_count,
                                  const uint32_t *indices,
                                  uint32_t index_count,
                                  MeshletGeometryData &out);
}
