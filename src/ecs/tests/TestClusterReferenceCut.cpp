// C3a：参考 cut（CPU）单测。
//
// 合成一条三级 DAG（误差随粗层递增）：
//   组 g0.error=5   组 g1.error=10   组 g2.error=FLT_MAX（terminal）
//   cluster 0/1 = g0 的叶（refined=none，深度 0）     → T < 5     选中
//   cluster 2   = g0 产出、属 g1（refined=g0，深度 1）→ 5 <= T < 10 选中
//   cluster 3   = g1 产出、属 g2（refined=g1，深度 2）→ T >= 10   选中
//
// 钉住：单条判据、按 ID 升序、descoder_row 映射、容量「全有或全无」、阈值单调性、合法性自证。
// C3-1（contract §4.2e）另钉：相机逐组 NF（透视/正交/近裁剪守卫）、非法误差球硬报错、
//   单调闭包（含幂等）、合法替代审计（含断链反例）、view_error_scale 16.16 定点、§6.23 阈值阶梯。

#include <hgl/scene/geo/ClusterReferenceCut.h>

#include <hgl/log/Log.h>

#include <cfloat>
#include <cmath>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl::scene;
    using hgl::AnsiString;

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

    /// MakeDag 的变体开关：默认是一条完整合法的三级链。
    struct DagOptions
    {
        bool broken_chain = false;     ///< c3 不再 refine g1 ⇒ g1 无人接管（替代会留空洞）
        bool nan_error = false;        ///< g1.error 置 NaN ⇒ 相机判定必须硬报错
        bool negative_radius = false;  ///< g1.radius 置负 ⇒ 相机判定必须硬报错
        bool g0_at_eye = false;        ///< g0 球心压到视点上 ⇒ 近裁剪守卫必须置真
    };

    ClusterGeometryData MakeDag(const DagOptions &opt = DagOptions())
    {
        ClusterGeometryData clusters;

        clusters.metas.Resize(4);
        clusters.bounds.Resize(4);
        clusters.descriptors.Resize(4);
        clusters.groups.Resize(3);
        clusters.members.Resize(4);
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
            opt.broken_chain ? MetaSpec{ 2, ~0u, 2 }    // 断链：没人接管 g1
                             : MetaSpec{ 2, 1,   2 },   // g1 产出、属 g2（terminal）
        };
        for (int c = 0; c < 4; ++c)
        {
            ssbo::ClusterMetaRow &meta = clusters.metas[c];
            meta.owner_group = metas[c].owner;
            meta.refined_group = metas[c].refined;
            ssbo::SetClusterDepthFlags(meta, metas[c].depth,
                metas[c].refined == ~0u ? ssbo::kClusterFlagLeaf : 0u);
        }

        // 误差球：g0 在原点，g1/g2 远在 z=-5000（相机朝 -Z）
        struct GroupSpec { float error; float cz; float radius; int32_t depth; uint32_t flags; };
        const GroupSpec specs[3] = {
            { 5.0f, 0.0f,    1.0f, 0, 0u },
            { 10.0f, -5000.0f, 1.0f, 1, 0u },
            { FLT_MAX, -5000.0f, 1.0f, 2, ssbo::kClusterGroupFlagTerminal },
        };
        const uint32_t member_first[3] = { 0, 2, 3 };
        const uint32_t member_count[3] = { 2, 1, 1 };
        for (int g = 0; g < 3; ++g)
        {
            ssbo::ClusterGroupRow &grp = clusters.groups[g];
            grp.error_ext = hgl::math::Vector4f(specs[g].error, 0, 0, 0);
            grp.center_radius = hgl::math::Vector4f(0.0f, 0.0f, specs[g].cz, specs[g].radius);
            grp.depth = specs[g].depth;
            grp.member_first = member_first[g];
            grp.member_count = member_count[g];
            grp.flags = specs[g].flags;
        }
        if (opt.nan_error)
            clusters.groups[1].error_ext.x = NAN;
        if (opt.negative_radius)
            clusters.groups[1].center_radius.w = -1.0f;
        if (opt.g0_at_eye)
            clusters.groups[0].center_radius.z = 5.0f;   // 视点在 (0,0,5)：dist = 0

        clusters.members[0].cluster_index = 0;
        clusters.members[1].cluster_index = 1;
        clusters.members[2].cluster_index = 2;
        clusters.members[3].cluster_index = 3;
        clusters.leaf_ids[0].cluster_index = 0;
        clusters.leaf_ids[1].cluster_index = 1;

        clusters.max_depth = 2;
        return clusters;
    }

    /// §4.2e 的相机口径：scale=1、proj11=1、1080 高、near=0.01（与离线自检夹具同参）
    ClusterCameraParams MakeCamera(const double eye_z, const float pixel_threshold,
                                   const bool ortho = false)
    {
        ClusterCameraParams cam;
        cam.forward[2] = -1.0;
        cam.eye[0] = 0.0;
        cam.eye[1] = 0.0;
        cam.eye[2] = eye_z;
        cam.scale = 1.0;
        cam.proj11 = 1.0;
        cam.viewport_height = 1080.0;
        cam.near_plane = 0.01;
        cam.pixel_threshold = pixel_threshold;
        cam.ortho = ortho;
        return cam;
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

    // ─────────────────────────────────────────────────────────────────────────
    // C3-1（contract §4.2e）：相机逐组判定 + 单调闭包 + 合法替代审计
    // ─────────────────────────────────────────────────────────────────────────

    // ── 远相机：全链可落到最粗表示，等于 tri_lowest ──
    ssbo::ClusterSelectedRow cam_rows[4]{};
    ClusterCutStats cam_stats;
    {
        const ClusterGeometryData dag = MakeDag();
        const ClusterAbiResult r = BuildClusterCameraCut(dag, MakeCamera(1.0e6, 1.0e6f), wi, 4, cam_rows, cam_stats);
        Check(r.ok, "远相机 cut 应成功");
        Check(cam_stats.valid, "远相机 cut 应通过合法替代审计");
        Check(cam_stats.selected_triangles == cam_stats.tri_lowest, "远相机应落到覆盖下界 tri_lowest");
        Check(cam_stats.tri_leaf == 200 && cam_stats.tri_lowest == 20, "覆盖上下界应为 200 / 20");
        Check(cam_stats.selected_clusters == 1 && cam_rows[0].cluster_index == 3, "远相机应只选最粗层");
        Check(cam_stats.closure_flips == 0, "远相机的 nf 天然单调，闭包不应补真");
        Check(cam_stats.hole_leaves == 0 && cam_stats.duplicate_leaves == 0
              && cam_stats.substitute_mismatches == 0, "远相机审计应全零");
        Check(cam_rows[0].descriptor_row == kDescriptorFirst + 3, "相机 cut 也应走唯一合法映射");
        Check(cam_rows[0].instance_row == 7 && cam_rows[0].part_row == 3, "相机 cut 身份应来自 WorkItem");
    }

    // ── 近相机：链整体细化到叶，且绘制量不低于远相机 ──
    {
        const ClusterGeometryData dag = MakeDag();
        ClusterCutStats near_stats;
        ssbo::ClusterSelectedRow near_rows[4]{};
        const ClusterAbiResult rn = BuildClusterCameraCut(dag, MakeCamera(5.0, 1.0f), wi, 4, near_rows, near_stats);
        Check(rn.ok, "近相机 cut 应成功");
        Check(near_stats.valid && near_stats.closure_flips == 0, "近相机全链细化，无需闭包");
        Check(near_stats.selected_triangles == near_stats.tri_leaf, "近相机应落到覆盖上界 tri_leaf");
        Check(near_stats.selected_clusters == 2, "近相机应选中 2 个叶");
        Check(cam_stats.selected_triangles <= int(near_stats.selected_triangles),
              "远相机绘制量不得高于近相机");
    }

    // ── 非单调 nf 必须被闭包补真（§6.22 运行时侧）──
    {
        const ClusterGeometryData dag = MakeDag();
        hgl::ValueArray<uint8_t> nf;
        AnsiString err;
        // 阈值 2：g0 像素误差 675 → 真；g1 像素误差 ≈1.08 → 假 ⇒ 「粗端假、细端真」的链断裂
        Check(ComputeClusterNeedsFinerCamera(dag, MakeCamera(5.0, 2.0f), nf, err),
              "闭包夹具的相机判定应成功");
        Check(nf[0] == 1 && nf[1] == 0 && nf[2] == 1, "闭包夹具的原始 nf 应非单调");

        ClusterGroupIndex index;
        Check(index.Build(dag), "group 索引应构建成功");
        const uint32_t flips = MonotoneClusterClosure(dag, index, nf);
        Check(flips == 1, "闭包应向粗侧补真 1 组");
        Check(nf[0] == 1 && nf[1] == 1 && nf[2] == 1, "闭包后 nf 应单调");
        Check(MonotoneClusterClosure(dag, index, nf) == 0, "闭包应幂等");

        ClusterCutStats closed;
        ssbo::ClusterSelectedRow closed_rows[4]{};
        const ClusterAbiResult rc = BuildClusterCameraCut(dag, MakeCamera(5.0, 2.0f), wi, 4, closed_rows, closed);
        Check(rc.ok && closed.valid, "闭包后的 cut 应合法");
        Check(closed.closure_flips == 1, "BuildClusterCameraCut 应上报 closure_flips");
        Check(closed.selected_triangles == 200 && closed.selected_clusters == 2,
              "闭包后应回到叶覆盖（不得同时留空洞与重复）");
    }

    // ── 正交与透视在同参数下必须不同（正交无距离分母）──
    {
        const ClusterGeometryData dag = MakeDag();
        ClusterCutStats persp, ortho;
        ssbo::ClusterSelectedRow pr[4]{}, orr[4]{};
        Check(BuildClusterCameraCut(dag, MakeCamera(1.0e6, 1000.0f), wi, 4, pr, persp).ok, "透视 cut 应成功");
        Check(BuildClusterCameraCut(dag, MakeCamera(1.0e6, 1000.0f, true), wi, 4, orr, ortho).ok,
              "正交 cut 应成功");
        Check(ortho.valid && persp.valid, "两种投影都应通过审计");
        Check(ortho.selected_triangles > persp.selected_triangles,
              "正交下远处仍算大像素误差，应比透视更细");
    }

    // ── 近裁剪面守卫：球跨近裁剪面一律要求更细（§4.2e）──
    {
        DagOptions opt;
        opt.g0_at_eye = true;   // g0 球心压到视点 (0,0,5)：dist = 0
        const ClusterGeometryData dag = MakeDag(opt);
        hgl::ValueArray<uint8_t> nf;
        AnsiString err;
        Check(ComputeClusterNeedsFinerCamera(dag, MakeCamera(5.0, 1.0e6f), nf, err),
              "守卫用例的相机判定应成功");
        Check(nf[0] == 1, "球心即视点时 dist<=r+near 必须置真，与阈值无关");
    }

    // ── 误差球字段非法：硬报错，不得回退成保守为真 ──
    {
        ClusterGeometryData dag = MakeDag();
        ClusterCameraParams cam = MakeCamera(0.0, 1000000.0f);
        cam.near_plane = 1.0;
        dag.groups[0].center_radius = hgl::math::Vector4f(0.8f, 0.0f, -1.0f, 0.1f);
        hgl::ValueArray<uint8_t> nf;
        AnsiString err;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "偏轴球跨近面必须细化");

        dag.groups[0].center_radius = hgl::math::Vector4f(0.8f, 0.0f, -1.125f, 0.125f);
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "近面相切必须细化");
        dag.groups[0].center_radius.z = -1.0625f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "近面内侧必须细化");
        dag.groups[0].center_radius.z = -1.12500011920928955078125f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "近面外一浮点单位仍保守细化");
        dag.groups[0].center_radius.z = -1.1875f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 0,
              "近面外侧遵循像素阈值");
        dag.groups[0].center_radius.z = 1.0f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "相机后方保守细化");

        cam.forward[0] = -1.0;
        cam.forward[2] = 0.0;
        dag.groups[0].center_radius = hgl::math::Vector4f(-1.0f, 0.8f, 0.0f, 0.1f);
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "旋转相机使用旋转后的近平面");
        cam.forward[0] = -0.6;
        cam.forward[2] = -0.8;
        dag.groups[0].center_radius = hgl::math::Vector4f(-0.6f, 0.8f, -0.8f, 0.125f);
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "斜向旋转相机的近平面使用保守余量");

        cam.forward[0] = 0.0;
        cam.forward[2] = -1.0;
        cam.proj11 = 2.0;
        cam.viewport_height = 1.0;
        cam.pixel_threshold = 2.5f;
        dag.groups[0].center_radius = hgl::math::Vector4f(0.0f, 0.0f, -2.0f, 0.0f);
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 0,
              "像素误差等于阈值时不细化");
        cam.pixel_threshold = 2.499f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "像素误差超过阈值时细化");
        cam.pixel_threshold = 3.0f;
        cam.proj11 = -2.0;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 0,
              "负投影 Y 与正投影有相同误差");
        cam.viewport_height = 2.0;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "视口高度增大应提高细化要求");
        cam.viewport_height = 1.0;
        cam.proj11 = -4.0;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "更大投影尺度应提高细化要求");
        cam.ortho = true;
        cam.pixel_threshold = 4.0f;
        dag.groups[0].center_radius.z = -100.0f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "正交误差不随距离衰减");
    }

    {
        DagOptions opt;
        opt.nan_error = true;
        const ClusterGeometryData dag = MakeDag(opt);
        hgl::ValueArray<uint8_t> nf;
        AnsiString err;
        Check(!ComputeClusterNeedsFinerCamera(dag, MakeCamera(1.0e6, 1.0f), nf, err),
              "NaN 误差必须硬报错");
        Check(!err.IsEmpty(), "报错应带说明文本");

        DagOptions o2;
        o2.negative_radius = true;
        const ClusterGeometryData dag2 = MakeDag(o2);
        Check(!ComputeClusterNeedsFinerCamera(dag2, MakeCamera(1.0e6, 1.0f), nf, err),
              "负半径必须硬报错");

        ClusterCutStats st;
        ssbo::ClusterSelectedRow rows4[4]{};
        Check(!BuildClusterCameraCut(dag2, MakeCamera(1.0e6, 1.0f), wi, 4, rows4, st).ok,
              "非法误差球时整个相机 cut 必须失败");

        ClusterCameraParams bad = MakeCamera(1.0e6, 1.0f);
        bad.scale = 0.0;
        Check(!bad.IsValid(), "scale<=0 的相机无效");
        bad = MakeCamera(1.0e6, 1.0f);
        bad.viewport_height = NAN;
        Check(!bad.IsValid(), "viewport_height 非有限时相机无效");
        Check(!BuildClusterCameraCut(MakeDag(), bad, wi, 4, rows4, st).ok, "无效相机必须拒绝");
        bad = MakeCamera(1.0e6, 1.0f);
        bad.forward[2] = 0.0;
        Check(!bad.IsValid(), "零前向方向必须拒绝");
        bad.forward[2] = NAN;
        Check(!bad.IsValid(), "非有限前向方向必须拒绝");
        bad.forward[2] = -2.0;
        Check(!bad.IsValid(), "非单位前向方向必须拒绝");
    }

    {
        ClusterGeometryData dag = MakeDag();
        dag.groups[0].center_radius = hgl::math::Vector4f(0, 0, 0, 0);
        ClusterCameraParams cam = MakeCamera(100.0, 8.0f, true);
        cam.proj11 = 2.0;
        cam.viewport_height = 1.0;
        double m[16] = { 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        cam.l2w = m;
        hgl::ValueArray<uint8_t> nf;
        AnsiString err;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "单位矩阵 Frobenius 上界应大于 8/5");
        m[0] = -1;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "反射变换应被接受");
        m[0] = 0; m[1] = 1; m[4] = -1; m[5] = 0;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "旋转矩阵应被接受");
        m[0] = 1; m[1] = 0; m[4] = 0; m[5] = 3;
        cam.pixel_threshold = 15.0f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "非均匀缩放不得只取第一列");
        m[4] = 4; m[5] = 1;
        cam.pixel_threshold = 20.0f;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 1,
              "剪切应使用保守尺度");
        hgl::ValueArray<double> pixel_errors;
        Check(CollectClusterCameraPixelErrors(dag, cam, pixel_errors, err)
              && pixel_errors.GetCount() == 2, "剪切用例应提供像素误差");
        if (pixel_errors.GetCount() == 2)
        {
            const double bound = pixel_errors[0] / 5.0;
            const double directions[][3] = {
                {1, 0, 0}, {0, 1, 0}, {0, 0, 1},
                {0.7071067811865475, 0.7071067811865475, 0},
                {0.5773502691896258, 0.5773502691896258, 0.5773502691896258}
            };
            for (const auto &v : directions)
            {
                const double x = m[0] * v[0] + m[4] * v[1] + m[8] * v[2];
                const double y = m[1] * v[0] + m[5] * v[1] + m[9] * v[2];
                const double z = m[2] * v[0] + m[6] * v[1] + m[10] * v[2];
                Check(std::sqrt(x * x + y * y + z * z) <= bound,
                      "剪切后采样向量不得超过 Frobenius 上界");
            }
        }
        m[4] = 0; m[5] = 1; m[12] = 20; m[14] = -50;
        Check(ComputeClusterNeedsFinerCamera(dag, cam, nf, err) && nf[0] == 0,
              "平移不能改变正交像素误差");
        m[0] = 0;
        Check(!cam.IsValid(), "退化矩阵必须拒绝");
        m[0] = 1; m[3] = 1;
        Check(!cam.IsValid(), "非仿射矩阵必须拒绝");
        m[3] = 0; m[0] = NAN;
        Check(!cam.IsValid(), "非有限矩阵必须拒绝");
        m[0] = 1e200; m[5] = 1e200; m[10] = 1e200;
        Check(cam.IsValid(), "有限的大尺度矩阵不能因平方溢出被误拒绝");
        m[0] = 1.1e308; m[5] = 1.1e308; m[10] = 1.1e308;
        Check(!cam.IsValid(), "无法表示的范数必须拒绝");
    }

    // ── 合法替代审计的反例：断链（无人接管）必须记空洞与失配 ──
    {
        DagOptions opt;
        opt.broken_chain = true;
        const ClusterGeometryData dag = MakeDag(opt);
        ClusterCutStats st;
        ssbo::ClusterSelectedRow rows4[4]{};
        const ClusterAbiResult r = BuildClusterCameraCut(dag, MakeCamera(1.0e6, 1.0e6f), wi, 4, rows4, st);
        Check(r.ok, "审计是诊断，不改变落行成功性");
        Check(!st.valid, "断链 DAG 必须判非法");
        Check(st.hole_leaves >= 1, "无人接管的组被替代时应记空洞");
        Check(st.substitute_mismatches >= 1, "替代活动集应与 flat 规则失配");
        Check(!st.first_violation.IsEmpty(), "首个违规应带文本与下标");
        Check(st.violation_index != 0xFFFFFFFFu, "违规下标应被填写");
    }

    // ── 相机 cut 的容量与升序（全有或全无）──
    {
        const ClusterGeometryData dag = MakeDag();
        ssbo::ClusterSelectedRow small[1]{};
        small[0].cluster_index = 0xDEADBEEFu;
        ClusterCutStats st;
        const ClusterAbiResult r = BuildClusterCameraCut(dag, MakeCamera(5.0, 1.0f), wi, 1, small, st);
        Check(!r.ok, "相机 cut 容量不足必须失败");
        Check(small[0].cluster_index == 0xDEADBEEFu, "相机 cut 失败时不得写入任何行");
        Check(st.selected_clusters == 0, "相机 cut 失败时统计必须清零");
    }

    // ── view_error_scale 16.16 定点（§4.2e，GPU 唯一读入的屏幕缩放项）──
    {
        const ClusterCameraParams cam = MakeCamera(1.0e6, 1.0f);
        bool overflowed = true;
        const uint32_t enc = EncodeViewErrorScale(cam.PixelScale(), &overflowed);
        Check(!overflowed, "540 像素/单位不应饱和");
        Check(enc == 540u * 65536u, "1080 高、proj11=1 应编码为 540<<16");
        Check(DecodeViewErrorScale(enc) == 540.0, "解码应回到 540");
        Check(EncodeViewErrorScale(1.0e14, &overflowed) == 0xFFFFFFFFu && overflowed,
              "越界必须饱和到 u32 上限并上报");
        Check(EncodeViewErrorScale(-1.0, &overflowed) == 0u && overflowed, "负值应下溢报错为 0");
        Check(EncodeViewErrorScale(0.0, &overflowed) == 0u && !overflowed, "0 是合法值");
    }

    // ── §6.23 阈值阶梯在运行时侧复核：统一阈值不得闭包、须单调 ──
    {
        const ClusterGeometryData dag = MakeDag();
        const float depth_err[2] = { 5.0f, 10.0f };
        const float error_used = 10.0f;

        hgl::ValueArray<float> ladder;
        ladder.Resize(16);
        int n = 0;
        auto push = [&](const float v)
        {
            for (int i = 0; i < n; ++i) if (ladder[i] == v) return;
            ladder[n++] = v;
        };
        push(0.0f);
        for (const float v : depth_err) { push(v * 0.999f); push(v); push(v * 1.001f); }
        push(error_used);
        push(FLT_MAX * 0.5f);
        for (int i = 0; i < n; ++i)
            for (int j = i + 1; j < n; ++j)
                if (ladder[j] < ladder[i]) { const float t = ladder[i]; ladder[i] = ladder[j]; ladder[j] = t; }

        uint32_t previous = 0xFFFFFFFFu;
        bool monotone = true;
        bool all_valid = true;
        for (int i = 0; i < n; ++i)
        {
            ssbo::ClusterSelectedRow rows4[4]{};
            ClusterCutStats st;
            const ClusterAbiResult r = BuildClusterReferenceCut(dag, ladder[i], wi, 4, rows4, st);
            if (!r.ok || !st.valid) { all_valid = false; break; }
            if (st.closure_flips != 0) { all_valid = false; break; }   // §6.12：统一阈值天然单调
            if (st.selected_triangles > previous) monotone = false;
            previous = st.selected_triangles;
            if (st.tri_lowest > st.selected_triangles ||
                st.selected_triangles > st.tri_leaf) all_valid = false;
        }
        Check(n >= 6, "阈值阶梯应至少有 6 档");
        Check(all_valid, "统一阈值阶梯：每档都应合法、closure_flips==0 且落在覆盖上下界之间");
        Check(monotone, "统一阈值阶梯：三角形数必须单调不增");

        {   // T = FLT_MAX*0.5 ⇒ 只剩 terminal 标记之外的组被细化 ⇒ 覆盖下界
            ssbo::ClusterSelectedRow rows4[4]{};
            ClusterCutStats st;
            Check(BuildClusterReferenceCut(dag, FLT_MAX * 0.5f, wi, 4, rows4, st).ok, "极大阈值应成功");
            Check(st.selected_triangles == st.tri_lowest, "§6.19：极大阈值应等于 tri_lowest");
        }
        {   // §6.19 预算等式：T = error_used 时的绘制量等于覆盖下界
            ssbo::ClusterSelectedRow rows4[4]{};
            ClusterCutStats st;
            Check(BuildClusterReferenceCut(dag, error_used, wi, 4, rows4, st).ok, "预算阈值应成功");
            Check(st.selected_triangles == st.tri_lowest, "T=error_used 应命中 tri_lowest（预算等式）");
        }
    }

    // ── 相机判定与统一阈值在「等效阈值」下的一致性 sanity（terminal 恒真）──
    {
        const ClusterGeometryData dag = MakeDag();
        hgl::ValueArray<uint8_t> nf_u, nf_c;
        AnsiString err;
        Check(ComputeClusterNeedsFinerUniform(dag, 1.0f, nf_u, err), "统一 NF 应成功");
        Check(nf_u[0] == 1 && nf_u[1] == 1 && nf_u[2] == 1, "T=1 时三组都需细化（terminal 恒真）");
        Check(ComputeClusterNeedsFinerUniform(dag, 12.0f, nf_u, err), "统一 NF(12) 应成功");
        Check(nf_u[0] == 0 && nf_u[1] == 0 && nf_u[2] == 1, "T=12 时只有 terminal 需细化");
        Check(ComputeClusterNeedsFinerCamera(dag, MakeCamera(5.0, 1.0f), nf_c, err),
              "近处相机 NF 应成功");
        Check(nf_c[0] == 1 && nf_c[1] == 1 && nf_c[2] == 1, "近处相机 NF 应与极小阈值同形");

        ClusterGeometryData empty;
        Check(!ComputeClusterNeedsFinerUniform(empty, 1.0f, nf_c, err), "无 group 时统一 NF 不得越界");
        Check(!ComputeClusterNeedsFinerUniform(dag, FLT_MAX, nf_c, err), "FLT_MAX 不是合法阈值");
        Check(!ComputeClusterNeedsFinerUniform(dag, NAN, nf_c, err), "非有限阈值必须拒绝");
    }

    if (g_failed != 0)
    {
        GLogError("[TestClusterReferenceCut] %d/%d 项检查失败", g_failed, g_checks);
        return 1;
    }

    GLogInfo("[TestClusterReferenceCut] %d 项断言，失败 0", g_checks);
    return 0;
}
