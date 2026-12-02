#include<hgl/graph/geo/ClusterUploadRows.h>

namespace hgl::graph{

ClusterUploadRowsResult BuildClusterUploadDescriptors(
    const ClusterGeometryData &clusters,
    const uint32_t mesh_vertex_base, const uint32_t mesh_vertex_count,
    const uint32_t mesh_triangle_base, const uint32_t mesh_triangle_count,
    const uint32_t cluster_bounds_base,
    hgl::ValueArray<ssbo::MeshletDescriptorRow> &out)
{
    ClusterUploadRowsResult result;

    const int count = int(clusters.descriptors.GetCount());
    out.Resize(count);

    for (int c = 0; c < count; ++c)
    {
        const ssbo::MeshletDescriptorRow &s = clusters.descriptors[c];
        const uint32_t vertex_count_c = s.packed_counts & 0xFFu;
        const uint32_t triangle_count_c = (s.packed_counts >> 8) & 0xFFu;

        // 自证 1：bounds_index 必须是 Geometry-local cluster ID，
        // 否则「池行号 = cluster ID」这条寻址约定在 C2/C3 会静默错位。
        if (s.bounds_index != uint32_t(c))
        {
            result.error = "cluster descriptor bounds_index 与 cluster ID 不一致";
            return result;
        }

        // 自证 2：区间必须落在本次申请的池区间内（越界说明加载期 totals 与表不一致）。
        if (uint64_t(mesh_vertex_base) + s.vertex_offset + vertex_count_c
                > uint64_t(mesh_vertex_base) + mesh_vertex_count)
        {
            result.error = "cluster 顶点区间越界";
            return result;
        }
        if (uint64_t(mesh_triangle_base) + s.triangle_offset + triangle_count_c
                > uint64_t(mesh_triangle_base) + mesh_triangle_count)
        {
            result.error = "cluster 三角形区间越界";
            return result;
        }

        ssbo::MeshletDescriptorRow &d = out[c];
        d = s;
        d.vertex_offset = mesh_vertex_base + s.vertex_offset;
        d.triangle_offset = mesh_triangle_base + s.triangle_offset;
        d.bounds_index = cluster_bounds_base + uint32_t(c);
    }

    result.ok = true;
    return result;
}

}//namespace hgl::graph
