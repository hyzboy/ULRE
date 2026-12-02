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

        printf("[CUTPROBE] PASS（%u 档阈值，GPU 与 CPU 逐 ID 相等且三角形数单调不增）\n",
               static_cast<uint32_t>(sizeof(kThresholdLadder) / sizeof(kThresholdLadder[0])));
        fflush(stdout);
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
        (void)probe_failed_;
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<ClusterCutProbeApp>(OS_TEXT("Cluster Cut Probe"), argc, argv, 1280, 720);
}
