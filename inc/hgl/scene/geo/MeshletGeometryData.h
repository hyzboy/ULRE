#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/ssbo/ClusterRows.h>
#include <hgl/scene/ssbo/MeshletRows.h>
#include <hgl/scene/ssbo/DgfBlockRow.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::scene
{
    /**
    * Cluster DAG（Meshlet LOD）的 CPU 侧全量行镜像，来源包括：
    * - GLTFConvert 导出的 Geometry v4 GPU-Native 七段（含多层 LOD）；
    * - 运行时 BuildMeshletGeometryData 为内置/程序化几何生成的叶 DAG
    *   （每个 meshlet 一个 terminal group，深度恒为 0）。
    * 见 doc/meshlet-lod-build-contract.md §3/§4。叶 cluster 恒位于 [0, leaf_count) 前缀，
    * descriptors 的 vertex/triangle/bounds 偏移均为几何内 0 基局部偏移。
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

        /// 叶发布行（0 基）→ 稳定 cluster ID；v4 约定叶前置后等于行号本身。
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
        // DGF 模式：1 Cluster = 1 个 128B 块；Standard 模式为空。
        hgl::ValueArray<ssbo::DgfBlockRow> dgf_blocks;

        // GPU-Native 路径（Geometry v5 Standard / DGF 或运行时 BuildMeshletGeometryData）填充；
        // 旧独立 descriptors/bounds 仅保留给历史遗留的纯 CPU 测试形态。
        ClusterGeometryData clusters;

        bool HasClusterDag() const { return !clusters.IsEmpty(); }
        bool IsDgf() const { return !dgf_blocks.IsEmpty(); }

        void Clear()
        {
            descriptors.Clear();
            bounds.Clear();
            vertices.Clear();
            triangles.Clear();
            dgf_blocks.Clear();
            clusters.Clear();
        }

        bool IsValid() const
        {
            if (HasClusterDag())
            {
                if (IsDgf())
                    return clusters.IsValid() && vertices.GetCount() > 0
                        && dgf_blocks.GetCount() == clusters.descriptors.GetCount();
                return clusters.IsValid() && vertices.GetCount() > 0 && triangles.GetCount() > 0;
            }

            if (IsDgf())
                return false;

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
