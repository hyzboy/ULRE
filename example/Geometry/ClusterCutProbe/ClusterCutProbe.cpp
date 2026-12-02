// 阶段 C3b-2 探针示例：GPU compute cut 与 CPU 参考 cut 的逐 ID 对拍。
//
// 为什么是独立示例：本仓库的 GPU 判定全部走「示例 + 自检」，没有创建设备的单测；
// 探针需要在真实设备上 dispatch 一次 compute 并回读，所以给它一个最小示例外壳。
//
// 运行：
//   ClusterCutProbe                       # 默认资产 = res/model/nordic_forest_rock_…
//   CUTPROBE_GEO=<path.geometry>          # 覆盖资产（.geometry 文件）
//   CUTPROBE_FRAMES=N                     # 跑满 N 帧后自动退出（默认 4）
//
// 判据（contract §4.2c）：
//   * 每个阈值下 GPU 选中集合与 CPU 参考 cut **逐 ID 相等**（CompareClusterCutSets）；
//   * 阈值升高时绘制三角形数单调不增（far.tri <= near.tri 的静态等价形式）；
//   * 任一不满足 ⇒ 打印 [CUTPROBE] ... FAIL。

#include <hgl/framework/AppFramework.h>
#include <hgl/framework/WorkManager.h>
#include <hgl/graph/geo/GeometryVertexFormat.h>
#include <hgl/graph/geo/LoadGeometry.h>
#include <hgl/graph/geo/VKGeometry.h>
#include <hgl/graph/geo/ClusterSelectionBuilder.h>
#include <hgl/graph/geo/ClusterReferenceCut.h>
#include <hgl/graph/ssbo/ClusterWorkItem.h>
#include <hgl/ecs/support/cull/ClusterCutProbe.h>
#include <hgl/log/Log.h>
#include <hgl/mtl/ShaderLibrarySource.h>
#include <hgl/type/StdString.h>
#include <hgl/type/String.h>
#include <hgl/vk/VKDevice.h>

#include "../../Shared/ExampleAppBase.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace hgl;
using namespace hgl::graph;

namespace
{
    constexpr const char *kDefaultGeometry =
        "res/model/nordic_forest_rock_small_xjijbgx_raw.StaticMesh/"
        "nordic_forest_rock_small_xjijbgx_raw.geometry";

    /// 阈值梯度（世界单位误差）：覆盖「全叶 → 中间层 → 最粗层」三段
    constexpr float kThresholdLadder[] = { 0.5f, 2.0f, 8.0f, 32.0f, 128.0f };

    /// 相机档（contract §4.2f 用例挑选）：阈值取自 CPU 参考的像素误差分布，
    /// 保证 CPU(double)/GPU(float) 的判定离阈值足够远；贴边用例没有判定意义。
    enum CameraRegime
    {
        kRegimeCoarse,   // 阈值高于全部像素误差 ⇒ 只保留最粗层
        kRegimeMid,      // 阈值落在最大相对间隙 ⇒ 粗中细混合（闭包补真的主要来源）
        kRegimeFine,     // 阈值低于全部正像素误差 ⇒ 全部细化到叶
    };

    static float PickCameraThreshold(const hgl::ValueArray<double> &px, CameraRegime regime)
    {
        const int n = px.GetCount();
        if (n == 0)
            return 1.0f;                     // 没有由数值决定的组：两侧同判，任意阈值等价

        if (regime == kRegimeCoarse)
            return float(px[n - 1] * 2.0 + 1.0);

        if (regime == kRegimeFine)
        {
            for (int i = 0; i < n; ++i)
            {
                if (px[i] > 0.0)
                    return float(px[i] * 0.5);
            }
            return 1.0f;                     // 像素误差全为 0：没有「比全部更小」的正阈值
        }

        // 中间档：在升序数组里找相对间隙最大的相邻对，阈值取中点
        double best_gap = -1.0;
        double mid = 0.5 * (px[0] + px[n - 1]);
        for (int i = 1; i < n; ++i)
        {
            const double lo = px[i - 1];
            const double hi = px[i];
            const double span = (hi > 1.0) ? hi : 1.0;
            const double gap = (hi - lo) / span;
            if (gap > best_gap)
            {
                best_gap = gap;
                mid = 0.5 * (lo + hi);
            }
        }
        return float(mid);
    }

    hgl::graph::GeometryVertexFormat MakeStandardFormat()
    {
        hgl::graph::GeometryVertexFormat gvf{
            {hgl::graph::VertexSemantic::Position, VF_V3F},
            {hgl::graph::VertexSemantic::TexCoord, VF_V2HF},
            {hgl::graph::VertexSemantic::Normal,   VF_V2UN8},
        };
        return gvf;
    }

    hgl::graph::GeometryVertexFormat MakeColorFormat()
    {
        hgl::graph::GeometryVertexFormat gvf{
            {hgl::graph::VertexSemantic::Position, VF_V3F},
            {hgl::graph::VertexSemantic::TexCoord, VF_V2HF},
            {hgl::graph::VertexSemantic::Normal,   VF_V2UN8},
            {hgl::graph::VertexSemantic::Color,    VF_V4F},
        };
        return gvf;
    }
}//namespace

// 探针判定结果 → 进程退出码（PASS 仍为 0，FAIL 非 0，供 CI 直接取用）
static int g_probe_exit = 0;

class ClusterCutProbeApp final : public ulre_example::ExampleAppBase
{
public:
    ClusterCutProbeApp()
    {
        SetupExampleConfig({
            "CUTPROBE",
            "cutprobedump",
            "CUTPROBESELF",
            2,
            2,
            { 1280, 720, 0, 2, 0 }
        });
    }

private:
    hgl::ecs::ClusterCutProbe probe_;
    hgl::graph::Geometry *geometry_ = nullptr;

    bool probe_done_ = false;
    bool probe_failed_ = false;

    bool LoadProbeGeometry()
    {
        auto *device = GetDevice();
        if (!device)
        {
            GLogError(u8"[CUTPROBE] 无 VkDevice");
            return false;
        }

        const char *env_path = getenv("CUTPROBE_GEO");
        const OSString path = hgl::ToOSString(env_path && env_path[0] ? env_path : kDefaultGeometry);

        // 顶点格式必须与文件一致；先按标准 PBR 布局试，再试带顶点色的布局。
        geometry_ = hgl::graph::LoadGeometry(device, MakeStandardFormat(), path);
        if (!geometry_)
            geometry_ = hgl::graph::LoadGeometry(device, MakeColorFormat(), path);

        if (!geometry_)
        {
            GLogError(u8"[CUTPROBE] 几何装载失败（顶点格式不匹配或文件缺失）：%ls", path.c_str());
            return false;
        }

        if (!geometry_->HasClusterDag())
        {
            GLogError(u8"[CUTPROBE] 该几何没有 Cluster DAG（需用 GLTFConvert --cluster-lod 重新转换）");
            return false;
        }

        GLogInfo(u8"[CUTPROBE] 几何就绪：geometry_id=%u cluster=%u（C1 全量表已上传=%d）",
                 geometry_->GetGeometryID(), geometry_->GetClusterCount(),
                 geometry_->HasClusterGpuTables() ? 1 : 0);
        return true;
    }

    void RunProbeOnce()
    {
        const auto &clusters = geometry_->GetClusterData();

        hgl::graph::ssbo::ClusterWorkItem work_item{};
        work_item.instance_row = 1;                          // 探针本地口径：任意非 0 身份
        work_item.part_row = 0;
        work_item.geometry_id = geometry_->GetGeometryID();
        work_item.cluster_first = 0;                         // 探针缓冲从行 0 开始
        work_item.cluster_count = static_cast<uint32_t>(clusters.metas.GetCount());
        work_item.group_first = 0;
        work_item.group_count = static_cast<uint32_t>(clusters.groups.GetCount());
        work_item.descriptor_first = 0;                      // 探针本地口径
        work_item.view_error_scale = 65536;
        work_item.flags = hgl::graph::ssbo::kClusterWorkItemFlagHasLod;

        uint32_t previous_triangles = 0xFFFFFFFFu;
        uint64_t cover_low = 0, cover_high = 0;
        bool first_threshold = true;

        for (const float threshold : kThresholdLadder)
        {
            hgl::ecs::ClusterCutProbeResult result;
            const bool ok = probe_.Run(clusters, work_item, threshold, result);

            printf("[CUTPROBE] thr=%-8.3f equal=%d cpu=%u gpu=%u tri=%u missing=%u extra=%u desc=%u\n",
                   double(threshold), result.equal ? 1 : 0,
                   result.cpu_selected, result.gpu_selected, result.cpu_triangles,
                   result.missing, result.extra, result.descriptor_mismatch);
            fflush(stdout);

            if (!ok || !result.equal)
            {
                printf("[CUTPROBE] FAIL thr=%.3f reason=%s\n",
                       double(threshold), result.error ? result.error : "(no reason)");
                fflush(stdout);
                probe_failed_ = true;
                return;
            }

            // 单调性：阈值升高 ⇒ 绘制三角形数不增
            if (result.cpu_triangles > previous_triangles)
            {
                printf("[CUTPROBE] FAIL 单调性：thr=%.3f tri=%u > 上一档 %u\n",
                       double(threshold), result.cpu_triangles, previous_triangles);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            previous_triangles = result.cpu_triangles;

            // C3-1 审计（contract §4.2e / §6.12 / §6.19）：统一阈值天然单调，绘制量落在覆盖上下界之间
            if (!result.cpu_valid || result.closure_flips != 0)
            {
                printf("[CUTPROBE] FAIL 审计 thr=%.3f valid=%d flips=%u hole=%u dup=%u mism=%u\n",
                       double(threshold), result.cpu_valid ? 1 : 0, result.closure_flips,
                       result.hole_leaves, result.duplicate_leaves, result.substitute_mismatches);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (uint64_t(result.cpu_triangles) < result.tri_lowest ||
                uint64_t(result.cpu_triangles) > result.tri_leaf)
            {
                printf("[CUTPROBE] FAIL 覆盖界 thr=%.3f tri=%u 不在 [%llu, %llu]\n",
                       double(threshold), result.cpu_triangles,
                       static_cast<unsigned long long>(result.tri_lowest),
                       static_cast<unsigned long long>(result.tri_leaf));
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (first_threshold)
            {
                cover_low = result.tri_lowest;
                cover_high = result.tri_leaf;
                first_threshold = false;
            }
        }

        printf("[CUTPROBE] audit: valid=1 flips=0 hole=0 dup=0 mism=0 tri_leaf=%llu tri_lowest=%llu\n",
               static_cast<unsigned long long>(cover_high),
               static_cast<unsigned long long>(cover_low));
        fflush(stdout);

        RunCameraProbeOnce(clusters, work_item);
        if (probe_failed_)
            return;

        printf("[CUTPROBE] PASS（%u 档阈值，GPU 与 CPU 逐 ID 相等且三角形数单调不增）\n",
               static_cast<uint32_t>(sizeof(kThresholdLadder) / sizeof(kThresholdLadder[0])));
        fflush(stdout);
    }

    // ── C3-2 相机梯度（contract §4.2f）：GPU 三核（NF→闭包→cut）与 CPU 参考相机 cut 对拍 ──
    void RunCameraProbeOnce(const ClusterGeometryData &clusters,
                            const hgl::graph::ssbo::ClusterWorkItem &work_item)
    {
        struct CameraCase
        {
            const char *name;
            double dist_factor;   // 视点距离 = 资产包围半径 × 该系数
            bool ortho;
            CameraRegime regime;
        };

        const CameraCase cases[] = {
            { "far-coarse",   64.0, false, kRegimeCoarse },
            { "far-mid",      64.0, false, kRegimeMid    },
            { "ortho-mid",    64.0, true,  kRegimeMid    },
            { "ortho-coarse", 64.0, true,  kRegimeCoarse },
            { "near-fine",     0.5, false, kRegimeFine   },
        };

        // 资产尺度无关：用 group 误差球的包围半径推视点距离（L1 范数上界即可）
        double bound = 1.0;
        for (int g = 0; g < clusters.groups.GetCount(); ++g)
        {
            const hgl::graph::ssbo::ClusterGroupRow &row = clusters.groups[g];
            double cx = double(row.center_radius.x); if (cx < 0.0) cx = -cx;
            double cy = double(row.center_radius.y); if (cy < 0.0) cy = -cy;
            double cz = double(row.center_radius.z); if (cz < 0.0) cz = -cz;
            double r = double(row.center_radius.w); if (r < 0.0) r = -r;
            const double ext = cx + cy + cz + r;
            if (ext > bound)
                bound = ext;
        }

        uint32_t tri[3] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };   // coarse / mid / fine
        bool leaf_all_refined = false;

        for (const CameraCase &c : cases)
        {
            ClusterCameraParams cam{};
            cam.eye[0] = 0.0;
            cam.eye[1] = 0.0;
            cam.eye[2] = bound * c.dist_factor;
            cam.scale = 1.0;
            cam.proj11 = 1.0;
            cam.viewport_height = 1080.0;      // ⇒ px = 540
            cam.near_plane = 0.01;
            cam.ortho = c.ortho;
            cam.pixel_threshold = 1.0f;        // 占位：统计像素误差不用阈值

            hgl::ValueArray<double> px;
            AnsiString err;
            if (!CollectClusterCameraPixelErrors(clusters, cam, px, err))
            {
                printf("[CUTPROBE] FAIL cam=%s 像素误差统计：%s\n", c.name, err.c_str());
                fflush(stdout);
                probe_failed_ = true;
                return;
            }

            cam.pixel_threshold = PickCameraThreshold(px, c.regime);
            if (c.regime == kRegimeFine)
                leaf_all_refined = (px.GetCount() > 0 && px[0] > 0.0);

            hgl::ecs::ClusterCutProbeResult result;
            const bool ok = probe_.RunCamera(clusters, work_item, cam, result);

            printf("[CUTPROBE] cam=%-13s equal=%d cpu=%u gpu=%u tri=%u flips=%u margin=%.3e\n",
                   c.name, result.equal ? 1 : 0, result.cpu_selected, result.gpu_selected,
                   result.cpu_triangles, result.closure_flips, result.decision_margin);
            fflush(stdout);

            if (!ok || !result.equal || result.missing || result.extra || result.descriptor_mismatch)
            {
                printf("[CUTPROBE] FAIL cam=%s missing=%u extra=%u desc=%u reason=%s\n",
                       c.name, result.missing, result.extra, result.descriptor_mismatch,
                       result.error ? result.error : "(no reason)");
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (!result.cpu_valid || result.hole_leaves || result.duplicate_leaves ||
                result.substitute_mismatches)
            {
                printf("[CUTPROBE] FAIL cam=%s 审计不合法 valid=%d hole=%u dup=%u mism=%u\n",
                       c.name, result.cpu_valid ? 1 : 0, result.hole_leaves,
                       result.duplicate_leaves, result.substitute_mismatches);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            // GPU 诊断：非法误差球/越界必须为 0，闭包翻转次数必须与 CPU 参考一致（§4.2f）
            if (result.gpu_diag_illegal || result.gpu_closure_flips != result.closure_flips)
            {
                printf("[CUTPROBE] FAIL cam=%s GPU 诊断 illegal=%d flips gpu=%u cpu=%u\n",
                       c.name, result.gpu_diag_illegal, result.gpu_closure_flips, result.closure_flips);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (result.decision_margin < hgl::ecs::ClusterCutProbeResult::kMinDecisionMargin)
            {
                printf("[CUTPROBE] FAIL cam=%s 判定余量 %.3e < %.1e（组 %u）\n",
                       c.name, result.decision_margin, hgl::ecs::ClusterCutProbeResult::kMinDecisionMargin,
                       result.margin_group);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (result.cpu_selected == 0 ||
                uint64_t(result.cpu_triangles) < result.tri_lowest ||
                uint64_t(result.cpu_triangles) > result.tri_leaf)
            {
                printf("[CUTPROBE] FAIL cam=%s selected=%u tri=%u 不在 [%llu, %llu]\n",
                       c.name, result.cpu_selected, result.cpu_triangles,
                       static_cast<unsigned long long>(result.tri_lowest),
                       static_cast<unsigned long long>(result.tri_leaf));
                fflush(stdout);
                probe_failed_ = true;
                return;
            }

            if (c.regime == kRegimeCoarse)
            {
                // 阈值高于全部像素误差 ⇒ 只有 terminal 组判真 ⇒ 必须落在最粗界上
                if (uint64_t(result.cpu_triangles) != result.tri_lowest)
                {
                    printf("[CUTPROBE] FAIL cam=%s 最粗档 tri=%u != tri_lowest=%llu\n",
                           c.name, result.cpu_triangles,
                           static_cast<unsigned long long>(result.tri_lowest));
                    fflush(stdout);
                    probe_failed_ = true;
                    return;
                }
                tri[kRegimeCoarse] = result.cpu_triangles;
            }
            else if (c.regime == kRegimeFine)
            {
                // 全部组判真 ⇒ 选中集合必须是完整叶集合
                if (leaf_all_refined && uint64_t(result.cpu_triangles) != result.tri_leaf)
                {
                    printf("[CUTPROBE] FAIL cam=%s 最细档 tri=%u != tri_leaf=%llu\n",
                           c.name, result.cpu_triangles,
                           static_cast<unsigned long long>(result.tri_leaf));
                    fflush(stdout);
                    probe_failed_ = true;
                    return;
                }
                tri[kRegimeFine] = result.cpu_triangles;
            }
            else if (tri[kRegimeMid] == 0xFFFFFFFFu || result.cpu_triangles < tri[kRegimeMid])
            {
                tri[kRegimeMid] = result.cpu_triangles;   // 两档 mid 取更小者参与单调性检查
            }
        }

        // 同资产上的相机梯度必须单调：最粗 ≤ 中间 ≤ 最细
        if (!(tri[kRegimeCoarse] <= tri[kRegimeMid] && tri[kRegimeMid] <= tri[kRegimeFine]))
        {
            printf("[CUTPROBE] FAIL 相机梯度单调性 coarse=%u mid=%u fine=%u\n",
                   tri[kRegimeCoarse], tri[kRegimeMid], tri[kRegimeFine]);
            fflush(stdout);
            probe_failed_ = true;
            return;
        }

        printf("[CUTPROBE] cam: 5 例相机 cut（far/ortho/near）与 CPU 参考逐 ID 相等，GPU 闭包计数与 CPU 一致\n");
        fflush(stdout);

        ClusterGroupIndex index;
        if (!index.Build(clusters))
        {
            printf("[CUTPROBE] FAIL 闭包搜索：组索引构建失败\n");
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        RunClosureCaseSearch(clusters, index, work_item, bound);
    }

    // ── 闭包补真反例搜索（contract §4.2f）────────────────────────────────
    // 真实资产的误差沿链单调，随手挑的阈值往往一次都不用补真；而 GPU 闭包核只有
    // 在 closure_flips > 0 时才真正被检验。这里在 CPU 侧网格扫描「视点距离 × 正交 ×
    // 像素误差分位」，挑补真次数最多且判定余量达标的一组相机，再交给 GPU 三核对拍。
    // 扫不到反例（该 DAG 的像素判据天然单调）时如实打印，不伪造用例。
    void RunClosureCaseSearch(const ClusterGeometryData &clusters,
                              ClusterGroupIndex &index,
                              const hgl::graph::ssbo::ClusterWorkItem &work_item,
                              double bound)
    {
        static const double kDistFactors[] = { 0.125, 0.25, 0.5, 1.0, 2.0, 4.0, 8.0, 16.0 };
        static const double kQuantiles[] = { 0.1, 0.25, 0.5, 0.75, 0.9 };

        ClusterCameraParams best{};
        uint32_t best_flips = 0;
        double best_margin = 0.0;
        int scanned = 0;

        hgl::ValueArray<uint8_t> nf;

        for (const double factor : kDistFactors)
        {
            for (int o = 0; o < 2; ++o)
            {
                ClusterCameraParams cam{};
                cam.eye[0] = 0.0;
                cam.eye[1] = 0.0;
                cam.eye[2] = bound * factor;
                cam.scale = 1.0;
                cam.proj11 = 1.0;
                cam.viewport_height = 1080.0;
                cam.near_plane = 0.01;
                cam.ortho = (o != 0);
                cam.pixel_threshold = 1.0f;

                hgl::ValueArray<double> px;
                AnsiString err;
                if (!CollectClusterCameraPixelErrors(clusters, cam, px, err))
                    continue;
                const int n = px.GetCount();
                if (n == 0)
                    continue;                       // 没有数值决定的组，该视点无判定意义

                for (const double q : kQuantiles)
                {
                    int i = int(q * double(n - 1));
                    if (i >= n - 1)
                        i = n - 2;
                    // 阈值取相邻两个不同像素值的中点，避开两侧浮点口径的贴边判定
                    double hi = px[i + 1];
                    double lo = px[i];
                    if (!(hi > lo))
                    {
                        int j = i + 1;
                        while (j < n && !(px[j] > lo))
                            ++j;
                        if (j >= n)
                            continue;
                        hi = px[j];
                    }
                    cam.pixel_threshold = float(0.5 * (lo + hi));

                    if (!ComputeClusterNeedsFinerCamera(clusters, cam, nf, err))
                        continue;
                    const uint32_t flips = MonotoneClusterClosure(clusters, index, nf);
                    ++scanned;
                    if (flips <= best_flips)
                        continue;

                    uint32_t mg = 0;
                    const double margin = ClusterCameraDecisionMargin(clusters, cam, &mg);
                    if (margin < hgl::ecs::ClusterCutProbeResult::kMinDecisionMargin)
                        continue;                   // 贴边判定：换候选，不放宽门槛

                    best = cam;
                    best_flips = flips;
                    best_margin = margin;
                }
            }
        }

        if (best_flips == 0)
        {
            printf("[CUTPROBE] closure: 扫描 %d 组相机/阈值，补真次数均为 0"
                   "（该资产误差沿链单调 ⇒ 像素判据天然单调；补真路径由合成单元测试覆盖）\n",
                   scanned);
            fflush(stdout);
            return;
        }

        hgl::ecs::ClusterCutProbeResult result;
        const bool ok = probe_.RunCamera(clusters, work_item, best, result);
        printf("[CUTPROBE] cam=closure-case  equal=%d cpu=%u gpu=%u tri=%u flips=%u margin=%.3e\n",
               result.equal ? 1 : 0, result.cpu_selected, result.gpu_selected,
               result.cpu_triangles, result.closure_flips, result.decision_margin);
        fflush(stdout);

        if (!ok || !result.equal || result.missing || result.extra || result.descriptor_mismatch ||
            !result.cpu_valid || result.gpu_diag_illegal ||
            result.gpu_closure_flips != result.closure_flips || result.closure_flips == 0 ||
            result.decision_margin < hgl::ecs::ClusterCutProbeResult::kMinDecisionMargin)
        {
            printf("[CUTPROBE] FAIL cam=closure-case flips cpu=%u gpu=%u margin=%.3e reason=%s\n",
                   result.closure_flips, result.gpu_closure_flips, result.decision_margin,
                   result.error ? result.error : "(no reason)");
            fflush(stdout);
            probe_failed_ = true;
            return;
        }

        printf("[CUTPROBE] closure: %d 组扫描命中反例，补真 %u 次，GPU 闭包核与 CPU 计数一致\n",
               scanned, best_flips);
        fflush(stdout);
        (void)best_margin;
    }

protected:
    bool OnInit() override
    {
        if (!LoadProbeGeometry())
            return false;

        if (!probe_.Init(GetGraphicsContext()))
            return false;

        return true;
    }

    void OnTick(double delta_time) override
    {
        (void)delta_time;

        if (probe_done_ || !geometry_)
            return;

        // 等两帧：设备/队列首帧噪声不参与判定
        if (GetCurrentFrame() < 2)
            return;

        RunProbeOnce();
        probe_done_ = true;
        g_probe_exit = probe_failed_ ? 1 : 0;

        // 框架在定帧处用 std::exit(0) 结束进程，os_main 的返回码走不到 ⇒ 判定失败时
        // 直接以非 0 退出码结束（PASS 路径不变，仍由定帧退出，保留 done 行）
        if (probe_failed_)
            std::exit(1);
    }
};

int os_main(int argc, os_char **argv)
{
    const int rc = RunFramework<ClusterCutProbeApp>(OS_TEXT("Cluster Cut Probe"), argc, argv, 1280, 720);
    return rc != 0 ? rc : g_probe_exit;
}
