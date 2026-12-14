#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/ssbo/ClusterRows.h>
#include <hgl/scene/ssbo/MeshletRows.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::scene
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
        hgl::ValueArray<ssbo::ClusterMetaRow> metas;     // 与 bounds/descriptors 平行，覆盖全部 cluster
        hgl::ValueArray<ssbo::MeshletBoundsRow> bounds;   // 全部 cluster 的可见性 bounds（含累计误差）
        // R3：全部 cluster 的可绘制描述符行（阶段 C 上传全量表用）。
        // 与 metas/bounds 同序同长；descriptors[c] 的 bounds_index == c（Geometry-local）。
        hgl::ValueArray<ssbo::MeshletDescriptorRow> descriptors;
        hgl::ValueArray<ssbo::ClusterGroupRow> groups;    // 每 group 一行（terminal 组 error = FLT_MAX）
        hgl::ValueArray<ssbo::ClusterMemberRow> members;  // cluster 下标的划分表
        hgl::ValueArray<ssbo::ClusterMemberRow> leaf_ids; // 叶 cluster 下标（升序）
        uint32_t max_depth = 0;

        void Clear()
        {
            metas.ClearAndDeallocate();
            bounds.ClearAndDeallocate();
            descriptors.ClearAndDeallocate();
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
                && metas.GetCount() == descriptors.GetCount()
                && groups.GetCount() > 0
                && members.GetCount() >= groups.GetCount()
                && leaf_ids.GetCount() > 0;
        }

        /// 叶发布行（MeshletGeometryData::descriptors 的下标）→ 稳定 cluster ID。
        /// 阶段 C 用它对拍「发布集合」与「全量资产表」，禁止把发布行号当作 cluster ID。
        uint32_t LeafRowClusterId(uint32_t row) const
        {
            return (row < uint32_t(leaf_ids.GetCount())) ? leaf_ids[int(row)].cluster_index : ~0u;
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
            if (HasClusterDag())
                return clusters.IsValid() && vertices.GetCount() > 0 && triangles.GetCount() > 0;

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
