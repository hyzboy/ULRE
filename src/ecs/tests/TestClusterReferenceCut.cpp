// C3a：参考 cut（CPU）单测。
//
// 合成一条三级 DAG（误差随粗层递增）：
//   组 g0.error=5   组 g1.error=10   组 g2.error=FLT_MAX（terminal）
//   cluster 0/1 = g0 的叶（refined=none，深度 0）     → T < 5     选中
//   cluster 2   = g0 产出、属 g1（refined=g0，深度 1）→ 5 <= T < 10 选中
//   cluster 3   = g1 产出、属 g2（refined=g1，深度 2）→ T >= 10   选中
//
// 钉住：单条判据、按 ID 升序、descoder_row 映射、容量「全有或全无」、阈值单调性、合法性自证。

#include <hgl/graph/geo/ClusterReferenceCut.h>

#include <hgl/log/Log.h>

#include <cfloat>

namespace
{
    using namespace hgl::graph;

    int g_failed = 0;
    int g_checks = 0;

    void Check(const bool cond, const char *what)
    {
        ++g_checks;
        if (!cond)
        {
            ++g_failed;
            GLogError("[TestClusterReferenceCut] %s", what);
        }
    }

    constexpr uint32_t kDescriptorFirst = 100;

    ClusterGeometryData MakeDag()
    {
        ClusterGeometryData clusters;

        clusters.metas.Resize(4);
        clusters.bounds.Resize(4);
        clusters.descriptors.Resize(4);
        clusters.groups.Resize(3);
        clusters.members.Resize(3);
        clusters.leaf_ids.Resize(2);

        // 三角形数：叶多、粗少（用于验证阈值单调性）
        const uint32_t tris[4] = { 100, 100, 60, 20 };
        for (int c = 0; c < 4; ++c)
        {
            ssbo::MeshletDescriptorRow &desc = clusters.descriptors[c];
            desc.vertex_offset = uint32_t(c) * 64u;
            desc.triangle_offset = uint32_t(c) * 128u;
            desc.bounds_index = uint32_t(c);
            desc.packed_counts = 64u | ((tris[c] & 0xFFu) << 8);
        }

        struct MetaSpec { uint32_t owner; uint32_t refined; uint32_t depth; };
        const MetaSpec metas[4] = {
            { 0, ~0u, 0 },   // 叶
            { 0, ~0u, 0 },   // 叶
            { 1, 0,   1 },   // g0 产出、属 g1
            { 2, 1,   2 },   // g1 产出、属 g2（terminal）
        };
        for (int c = 0; c < 4; ++c)
        {
            ssbo::ClusterMetaRow &meta = clusters.metas[c];
            meta.owner_group = metas[c].owner;
            meta.refined_group = metas[c].refined;
            ssbo::SetClusterDepthFlags(meta, metas[c].depth, 0);
        }

        clusters.groups[0].error_ext = hgl::math::Vector4f(5.0f, 0, 0, 0);
        clusters.groups[1].error_ext = hgl::math::Vector4f(10.0f, 0, 0, 0);
        clusters.groups[2].error_ext = hgl::math::Vector4f(FLT_MAX, 0, 0, 0);

        clusters.members[0].cluster_index = 0;
        clusters.members[1].cluster_index = 1;
        clusters.members[2].cluster_index = 2;
        clusters.leaf_ids[0].cluster_index = 0;
        clusters.leaf_ids[1].cluster_index = 1;

        return clusters;
    }

    ssbo::ClusterWorkItem MakeWorkItem()
    {
        ssbo::ClusterWorkItem wi;
        wi.instance_row = 7;
        wi.part_row = 3;
        wi.geometry_id = 42;
        wi.cluster_first = 10;
        wi.cluster_count = 4;
        wi.group_first = 5;
        wi.group_count = 3;
        wi.descriptor_first = kDescriptorFirst;
        wi.flags = ssbo::kClusterWorkItemFlagHasLod;
        return wi;
    }
}//namespace

int main()
{
    const ClusterGeometryData clusters = MakeDag();
    const ssbo::ClusterWorkItem wi = MakeWorkItem();

    // ── 单条判据 ──
    Check(IsClusterSelectedAtThreshold(clusters, 0, 1.0f), "T=1 时叶应被选中");
    Check(!IsClusterSelectedAtThreshold(clusters, 2, 1.0f), "T=1 时中间层不应被选中");
    Check(!IsClusterSelectedAtThreshold(clusters, 3, 1.0f), "T=1 时最粗层不应被选中");
    Check(IsClusterSelectedAtThreshold(clusters, 2, 5.0f), "T=5 时中间层应被选中");
    Check(!IsClusterSelectedAtThreshold(clusters, 0, 5.0f), "T=5 时叶不应被选中");
    Check(IsClusterSelectedAtThreshold(clusters, 3, 10.0f), "T=10 时最粗层应被选中");
    Check(!IsClusterSelectedAtThreshold(clusters, 2, 10.0f), "T=10 时中间层不应被选中");
    Check(!IsClusterSelectedAtThreshold(clusters, 99, 1.0f), "越界 cluster 一律不选");

    // ── 参考 cut：内容与统计 ──
    ssbo::ClusterSelectedRow rows[4]{};
    ClusterCutStats stats;

    {
        const ClusterAbiResult r = BuildClusterReferenceCut(clusters, 1.0f, wi, 4, rows, stats);
        Check(r.ok, "T=1 应成功");
        Check(stats.selected_clusters == 2, "T=1 应选中 2 个叶");
        Check(stats.selected_triangles == 200, "T=1 三角形数应为 200");
        Check(stats.leaf_selected == 2 && stats.coarse_selected == 0, "T=1 应全为叶");
        Check(rows[0].cluster_index == 0 && rows[1].cluster_index == 1, "应按 ID 升序");
        Check(rows[1].descriptor_row == kDescriptorFirst + 1, "descriptor_row 应为 descriptor_first + ID");
        Check(rows[1].instance_row == 7 && rows[1].part_row == 3, "身份应来自 WorkItem");
        Check(VerifyClusterReferenceCut(clusters, 1.0f, wi, rows, 2).ok, "T=1 结果应通过自证");
    }

    {
        const ClusterAbiResult r = BuildClusterReferenceCut(clusters, 5.0f, wi, 4, rows, stats);
        Check(r.ok, "T=5 应成功");
        Check(stats.selected_clusters == 1 && stats.selected_triangles == 60, "T=5 应只选中间层 60 三角形");
        Check(stats.max_depth == 1, "T=5 的最大深度应为 1");
    }

    {
        const ClusterAbiResult r = BuildClusterReferenceCut(clusters, 12.0f, wi, 4, rows, stats);
        Check(r.ok, "T=12 应成功");
        Check(stats.selected_clusters == 1 && stats.selected_triangles == 20, "T=12 应只选最粗层 20 三角形");
        Check(stats.max_depth == 2, "T=12 的最大深度应为 2");
    }

    // ── 单调性：阈值升高，绘制三角形数不得增加 ──
    {
        const float ladder[] = { 0.5f, 1.0f, 4.9f, 5.0f, 9.9f, 10.0f, 100.0f };
        uint32_t previous = 0xFFFFFFFFu;
        bool monotone = true;
        bool all_ok = true;
        for (const float t : ladder)
        {
            const ClusterAbiResult r = BuildClusterReferenceCut(clusters, t, wi, 4, rows, stats);
            if (!r.ok)
            {
                all_ok = false;
                break;
            }
            if (stats.selected_triangles > previous)
                monotone = false;
            previous = stats.selected_triangles;
        }
        Check(all_ok, "阈值梯度上每一步都应成功");
        Check(monotone, "阈值升高时三角形数必须单调不增");
    }

    // ── 容量不足：全有或全无 ──
    {
        ssbo::ClusterSelectedRow small[1]{};
        small[0].cluster_index = 0xDEADBEEFu;
        ClusterCutStats bad_stats;
        const ClusterAbiResult r = BuildClusterReferenceCut(clusters, 1.0f, wi, 1, small, bad_stats);
        Check(!r.ok, "容量不足必须失败");
        Check(r.error != nullptr, "应带错误串");
        Check(small[0].cluster_index == 0xDEADBEEFu, "失败时不得写入任何行");
        Check(bad_stats.selected_clusters == 0 && bad_stats.selected_triangles == 0,
              "失败时统计必须清零");
    }

    // ── 无 DAG ──
    {
        ClusterGeometryData empty;
        ssbo::ClusterSelectedRow none[1]{};
        ClusterCutStats st;
        const ClusterAbiResult r = BuildClusterReferenceCut(empty, 1.0f, wi, 1, none, st);
        Check(!r.ok, "无 DAG 必须失败");
    }

    // ── 自证的反例：顺序错、映射错、判据不满足 ──
    {
        ssbo::ClusterSelectedRow bad[2]{};
        bad[0].instance_row = 7; bad[0].part_row = 3;
        bad[1].instance_row = 7; bad[1].part_row = 3;

        bad[0].cluster_index = 1; bad[0].descriptor_row = kDescriptorFirst + 1;
        bad[1].cluster_index = 0; bad[1].descriptor_row = kDescriptorFirst + 0;
        Check(!VerifyClusterReferenceCut(clusters, 1.0f, wi, bad, 2).ok, "乱序必须拒绝");

        bad[0].cluster_index = 0; bad[0].descriptor_row = kDescriptorFirst + 5;
        bad[1].cluster_index = 1; bad[1].descriptor_row = kDescriptorFirst + 1;
        Check(!VerifyClusterReferenceCut(clusters, 1.0f, wi, bad, 2).ok, "descriptor_row 错必须拒绝");

        bad[0].cluster_index = 0; bad[0].descriptor_row = kDescriptorFirst + 0;
        bad[1].cluster_index = 1; bad[1].descriptor_row = kDescriptorFirst + 1;
        bad[1].cluster_index = 2; bad[1].descriptor_row = kDescriptorFirst + 2;
        Check(!VerifyClusterReferenceCut(clusters, 1.0f, wi, bad, 2).ok, "T=1 下中间层不满足判据");
    }

    // ── 与 GPU 结果的对拍（集合相等，不看顺序）──
    {
        ssbo::ClusterSelectedRow ref[2]{};
        Check(BuildClusterReferenceCut(clusters, 1.0f, wi, 4, ref, stats).ok, "参考 cut 应成功");

        // 同集合、逆序 ⇒ 必须判等（GPU 侧 atomicAdd 追加顺序不稳定）
        ssbo::ClusterSelectedRow reversed[2]{};
        reversed[0] = ref[1];
        reversed[1] = ref[0];
        const ClusterCutParityReport same = CompareClusterCutSets(reversed, 2, ref, 2);
        Check(same.equal, "同集合逆序必须判等");
        Check(same.missing == 0 && same.extra == 0 && same.descriptor_mismatch == 0,
              "判等时三项计数应为 0");

        // 少一项
        const ClusterCutParityReport fewer = CompareClusterCutSets(ref, 1, ref, 2);
        Check(!fewer.equal, "少一项必须判不等");
        Check(fewer.missing == 1 && fewer.extra == 0, "少一项应记 missing=1");

        // 多一项（把中间层也塞进去）
        ssbo::ClusterSelectedRow more[3]{};
        more[0] = ref[0];
        more[1] = ref[1];
        more[2] = ref[1];
        more[2].cluster_index = 2;
        more[2].descriptor_row = kDescriptorFirst + 2;
        const ClusterCutParityReport extra = CompareClusterCutSets(more, 3, ref, 2);
        Check(!extra.equal, "多一项必须判不等");
        Check(extra.extra == 1 && extra.missing == 0, "多一项应记 extra=1");

        // ID 相同但描述符行不同
        ssbo::ClusterSelectedRow wrong[2]{};
        wrong[0] = ref[0];
        wrong[1] = ref[1];
        wrong[1].descriptor_row += 7;
        const ClusterCutParityReport desc = CompareClusterCutSets(wrong, 2, ref, 2);
        Check(!desc.equal, "描述符行不同必须判不等");
        Check(desc.descriptor_mismatch == 1, "应记 descriptor_mismatch=1");

        // 空对空
        const ClusterCutParityReport empty = CompareClusterCutSets(nullptr, 0, nullptr, 0);
        Check(empty.equal, "空集对空集应判等");
    }

    if (g_failed != 0)
    {
        GLogError("[TestClusterReferenceCut] %d/%d 项检查失败", g_failed, g_checks);
        return 1;
    }

    GLogInfo("[TestClusterReferenceCut] %d 项断言，失败 0", g_checks);
    return 0;
}
