// C1：Cluster DAG 全量描述符上传行（纯变换）单测。
//
// 覆盖三条硬判据：
//   1. 合法表 → vertex/triangle 换成池基址、bounds_index 换成 ClusterBoundsPool 行号；
//   2. bounds_index != 行号 → 拒绝（行号 = 稳定 cluster ID 的唯一真源，静默错位会让 C2/C3 读错行）；
//   3. 顶点/三角形区间越界 → 拒绝（加载期 totals 与描述符表不一致时不得上传）。

#include <hgl/scene/geo/ClusterUploadRows.h>

#include <hgl/log/Log.h>

#include <cstring>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl::scene;

    int g_failed = 0;
    int g_checks = 0;

    void Check(const bool cond, const char *what)
    {
        ++g_checks;
        if (!cond)
        {
            ++g_failed;
            GLogError("[TestClusterUploadRows] %s", what);
        }
    }

    ssbo::MeshletDescriptorRow MakeRow(const uint32_t vertex_offset, const uint32_t vertex_count,
                                      const uint32_t triangle_offset, const uint32_t triangle_count,
                                      const uint32_t bounds_index)
    {
        ssbo::MeshletDescriptorRow row;
        row.vertex_offset = vertex_offset;
        row.triangle_offset = triangle_offset;
        row.bounds_index = bounds_index;
        row.packed_counts = (vertex_count & 0xFFu) | ((triangle_count & 0xFFu) << 8);
        return row;
    }

    /// 3 个 cluster：c0 = 4 顶点/2 三角形，c1 = 8 顶点/4 三角形，c2 = 4 顶点/2 三角形。
    ClusterGeometryData MakeClusters(const bool break_bounds_id, const uint32_t bump_last_vertex)
    {
        ClusterGeometryData clusters;
        clusters.descriptors.Resize(3);
        clusters.bounds.Resize(3);
        clusters.metas.Resize(3);

        clusters.descriptors[0] = MakeRow(0, 4, 0, 2, 0);
        clusters.descriptors[1] = MakeRow(4, 8, 2, 4, break_bounds_id ? 7u : 1u);
        clusters.descriptors[2] = MakeRow(12 + bump_last_vertex, 4, 6, 2, 2);

        clusters.groups.Resize(1);
        clusters.members.Resize(3);
        clusters.leaf_ids.Resize(3);
        clusters.leaf_ids[0].cluster_index = 0;
        clusters.leaf_ids[1].cluster_index = 1;
        clusters.leaf_ids[2].cluster_index = 2;
        return clusters;
    }
}//namespace

int main()
{
    // ── 正例：池基址 vertex=1000/triangle=2000/bounds=3000，池容量刚好覆盖 ──
    {
        const ClusterGeometryData clusters = MakeClusters(false, 0);
        hgl::ValueArray<ssbo::MeshletDescriptorRow> rows;
        const ClusterUploadRowsResult r =
            BuildClusterUploadDescriptors(clusters, 1000, 16, 2000, 8, 3000, rows);

        Check(r.ok, "正例应通过");
        Check(r.error == nullptr, "正例不应带错误串");
        Check(rows.GetCount() == 3, "行数应等于 cluster 数");
        Check(rows[0].vertex_offset == 1000, "c0 vertex 应加上池基址");
        Check(rows[1].vertex_offset == 1004, "c1 vertex 应加上池基址");
        Check(rows[2].vertex_offset == 1012, "c2 vertex 应加上池基址");
        Check(rows[1].triangle_offset == 2002, "c1 triangle 应加上池基址");
        Check(rows[2].triangle_offset == 2006, "c2 triangle 应加上池基址");
        Check(rows[0].bounds_index == 3000, "c0 bounds 应换成池行号");
        Check(rows[2].bounds_index == 3002, "c2 bounds 应换成池行号");
        // 计数与其它字段必须原样保留（只换偏移）
        Check(rows[1].packed_counts == clusters.descriptors[1].packed_counts,
              "packed_counts 必须原样保留");
    }

    // ── 反例 1：bounds_index 不是行号 ──
    {
        const ClusterGeometryData clusters = MakeClusters(true, 0);
        hgl::ValueArray<ssbo::MeshletDescriptorRow> rows;
        const ClusterUploadRowsResult r =
            BuildClusterUploadDescriptors(clusters, 0, 16, 0, 8, 0, rows);
        Check(!r.ok, "bounds_index 错位必须拒绝");
        Check(r.error != nullptr && std::strstr(r.error, "bounds_index") != nullptr,
              "错误串应指出 bounds_index");
    }

    // ── 反例 2：顶点区间越出池范围 ──
    {
        const ClusterGeometryData clusters = MakeClusters(false, 1);   // c2 起点 +1 ⇒ 12+1+4 = 17 > 16
        hgl::ValueArray<ssbo::MeshletDescriptorRow> rows;
        const ClusterUploadRowsResult r =
            BuildClusterUploadDescriptors(clusters, 0, 16, 0, 8, 0, rows);
        Check(!r.ok, "顶点区间越界必须拒绝");
        Check(r.error != nullptr && std::strstr(r.error, "顶点") != nullptr,
              "错误串应指出顶点区间");
    }

    // ── 反例 3：三角形区间越出池范围 ──
    {
        const ClusterGeometryData clusters = MakeClusters(false, 0);
        hgl::ValueArray<ssbo::MeshletDescriptorRow> rows;
        const ClusterUploadRowsResult r =
            BuildClusterUploadDescriptors(clusters, 0, 16, 0, 7, 0, rows);   // 需要 8 条三角形
        Check(!r.ok, "三角形区间越界必须拒绝");
        Check(r.error != nullptr && std::strstr(r.error, "三角形") != nullptr,
              "错误串应指出三角形区间");
    }

    // ── 边界：0 个 cluster ⇒ 空表、不算失败（无 DAG 的几何走不到这里，但不得崩） ──
    {
        ClusterGeometryData clusters;
        hgl::ValueArray<ssbo::MeshletDescriptorRow> rows;
        const ClusterUploadRowsResult r =
            BuildClusterUploadDescriptors(clusters, 0, 0, 0, 0, 0, rows);
        Check(r.ok, "空表应通过");
        Check(rows.GetCount() == 0, "空表行数应为 0");
    }

    if (g_failed != 0)
    {
        GLogError(u8"[TestClusterUploadRows] %d/%d 项检查失败", g_failed, g_checks);
        return 1;
    }

    GLogInfo(u8"[TestClusterUploadRows] %d 项断言，失败 0", g_checks);
    return 0;
}
