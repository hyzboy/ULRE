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
#include <hgl/graph/module/GlobalSSBOBufferRegistry.h>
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
    // C3-3：第二个带 DAG 的 Geometry（默认与第一个同一资产文件），用来验证「真实共享池的
    // 非零基址 + 多 work item 同批不串扰」。两段池区间必须互不重叠。
    hgl::graph::Geometry *geometry2_ = nullptr;
    hgl::graph::ssbo::ClusterWorkItem wi_a_{};
    hgl::graph::ssbo::ClusterWorkItem wi_b_{};
    hgl::graph::ClusterPoolRanges pool_ranges_{};
    bool pool_ready_ = false;
    int pool_retry_ = 0;
    uint64_t pool_set_frame_ = 0;
    // 统一阈值阶梯上每档的单几何 GPU 命中数，供两元素批次（2 倍）交叉核对
    uint32_t ladder_gpu_[8] = {};
    uint32_t ladder_tri_[8] = {};
    uint32_t ladder_count_ = 0;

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

        // ── C3-3：第二个几何（默认同一资产文件再装载一次 = 独立 Geometry + 独立池区间）──
        const char *env_path2 = getenv("CUTPROBE_GEO2");
        const OSString path2 = hgl::ToOSString(
            (env_path2 && env_path2[0]) ? env_path2
                                        : (env_path && env_path[0] ? env_path : kDefaultGeometry));

        geometry2_ = hgl::graph::LoadGeometry(device, MakeStandardFormat(), path2);
        if (!geometry2_)
            geometry2_ = hgl::graph::LoadGeometry(device, MakeColorFormat(), path2);

        if (!geometry2_)
        {
            GLogError(u8"[CUTPROBE] 第二几何装载失败（顶点格式不匹配或文件缺失）：%ls", path2.c_str());
            return false;
        }
        if (geometry2_ == geometry_)
        {
            GLogError(u8"[CUTPROBE] 第二几何与第一几何是同一对象，无法验证多基址批次");
            return false;
        }
        if (!geometry2_->HasClusterDag())
        {
            GLogError(u8"[CUTPROBE] 第二几何没有 Cluster DAG：%ls", path2.c_str());
            return false;
        }

        GLogInfo(u8"[CUTPROBE] 第二几何就绪：geometry_id=%u cluster=%u",
                 geometry2_->GetGeometryID(), geometry2_->GetClusterCount());
        return true;
    }

    /// 区间是否重叠
    static bool RangesOverlap(const uint32_t a_first, const uint32_t a_count,
                              const uint32_t b_first, const uint32_t b_count)
    {
        return a_first < b_first + b_count && b_first < a_first + a_count;
    }

    // ── C3-3（contract §4.2f）：走真实共享池 ──────────────────────────────────────
    // 1) 把两个 Geometry 的 C1 全量表真正上传进全局池（LoadGeometry 只填 CPU 侧 DAG，
    //    注册由 GeometryCreater::Create 自动做，探针必须自己 EnsureMeshDrawParams）；
    // 2) 池区间必须非零且不重叠，否则「多基址」这个前提就是假的；
    // 3) WorkItem 一律由 BuildClusterWorkItem 从池偏移造（禁止手填 0，越界它自己会拒）；
    // 4) 探针的三表基址改指向 GlobalAddresses 的池地址，可写状态仍是探针私有缓冲。
    bool SetupSharedPool()
    {
        auto *device = GetDevice();
        auto *pool = GetGraphicsContext() ? GetGraphicsContext()->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!device || !pool || !pool->IsInitialized())
        {
            printf("[CUTPROBE] pool: 共享池未就绪（device=%p pool=%p inited=%d）\n",
                   (const void *)device, (const void *)pool,
                   (pool && pool->IsInitialized()) ? 1 : 0);
            fflush(stdout);
            return false;
        }

        if (!geometry_->EnsureMeshDrawParams(pool, device) ||
            !geometry2_->EnsureMeshDrawParams(pool, device))
        {
            printf("[CUTPROBE] pool: C1 全量表上传失败 id=%u / id=%u\n",
                   geometry_->GetGeometryID(), geometry2_->GetGeometryID());
            fflush(stdout);
            return false;
        }
        if (!geometry_->HasClusterGpuTables() || !geometry2_->HasClusterGpuTables())
        {
            GLogError(u8"[CUTPROBE] 上传后仍无 GPU 表");
            return false;
        }

        const uint32_t a_cluster = geometry_->GetClusterCount();
        const uint32_t a_group = geometry_->GetClusterGroupCount();
        const uint32_t b_cluster = geometry2_->GetClusterCount();
        const uint32_t b_group = geometry2_->GetClusterGroupCount();
        const uint32_t a_meta = geometry_->GetClusterMetaOffset();
        const uint32_t b_meta = geometry2_->GetClusterMetaOffset();
        const uint32_t a_grp = geometry_->GetClusterGroupOffset();
        const uint32_t b_grp = geometry2_->GetClusterGroupOffset();
        const uint32_t a_desc = geometry_->GetClusterDescriptorOffset();
        const uint32_t b_desc = geometry2_->GetClusterDescriptorOffset();

        printf("[CUTPROBE] pool: A id=%u meta=%u+%u group=%u+%u desc=%u | "
               "B id=%u meta=%u+%u group=%u+%u desc=%u\n",
               geometry_->GetGeometryID(), a_meta, a_cluster, a_grp, a_group, a_desc,
               geometry2_->GetGeometryID(), b_meta, b_cluster, b_grp, b_group, b_desc);
        fflush(stdout);

        // 至少一侧基址非零（先注册的一侧可能正好落在水位 0），且三段区间两两不重叠
        if (a_meta == 0 && b_meta == 0)
        {
            printf("[CUTPROBE] FAIL pool: 两个几何的 meta 基址都是 0（非零基址前提不成立）\n");
            fflush(stdout);
            return false;
        }
        if (b_cluster != a_cluster || b_group != a_group)
        {
            printf("[CUTPROBE] FAIL pool: 两几何 DAG 规模不同（A=%u/%u B=%u/%u），逐档相等判据不适用\n",
                   a_cluster, a_group, b_cluster, b_group);
            fflush(stdout);
            return false;
        }
        if (RangesOverlap(a_meta, a_cluster, b_meta, b_cluster) ||
            RangesOverlap(a_grp, a_group, b_grp, b_group) ||
            RangesOverlap(a_desc, a_cluster, b_desc, b_cluster))
        {
            printf("[CUTPROBE] FAIL pool: 两段池区间重叠\n");
            fflush(stdout);
            return false;
        }

        pool_ranges_.meta_capacity = pool->GetCapacity(GlobalSSBOType::ClusterMetaPool);
        pool_ranges_.descriptor_capacity = pool->GetCapacity(GlobalSSBOType::ClusterDescriptorPool);
        pool_ranges_.group_capacity = pool->GetCapacity(GlobalSSBOType::ClusterGroupPool);
        if (pool_ranges_.meta_capacity == 0 || pool_ranges_.group_capacity == 0 ||
            pool_ranges_.descriptor_capacity == 0)
        {
            printf("[CUTPROBE] FAIL pool: 池容量读不到（meta=%u group=%u desc=%u）\n",
                   pool_ranges_.meta_capacity, pool_ranges_.group_capacity,
                   pool_ranges_.descriptor_capacity);
            fflush(stdout);
            return false;
        }

        const uint64_t addr_meta = pool->GetGPUBase(GlobalSSBOType::ClusterMetaPool);
        const uint64_t addr_group = pool->GetGPUBase(GlobalSSBOType::ClusterGroupPool);
        const uint64_t addr_desc = pool->GetGPUBase(GlobalSSBOType::ClusterDescriptorPool);
        if (addr_meta == 0 || addr_group == 0 || addr_desc == 0)
        {
            printf("[CUTPROBE] FAIL pool: 池 GPU 基址为 0（meta=%llu group=%llu desc=%llu）\n",
                   (unsigned long long)addr_meta, (unsigned long long)addr_group,
                   (unsigned long long)addr_desc);
            fflush(stdout);
            return false;
        }

        hgl::ecs::ClusterCutProbePool probe_pool{};
        probe_pool.addr_meta = addr_meta;
        probe_pool.addr_group = addr_group;
        probe_pool.addr_descriptor = addr_desc;
        probe_pool.meta_capacity = pool_ranges_.meta_capacity;
        probe_pool.group_capacity = pool_ranges_.group_capacity;
        probe_pool.descriptor_capacity = pool_ranges_.descriptor_capacity;
        probe_.SetPoolSource(probe_pool);

        // ── WorkItem：只认 BuildClusterWorkItem 的口径（含区间越界自证）──
        hgl::graph::ClusterGeometryPoolRows rows_a{};
        rows_a.cluster_meta_base = a_meta;
        rows_a.cluster_descriptor_base = a_desc;
        rows_a.cluster_group_base = a_grp;

        hgl::graph::ClusterWorkItemRequest req_a{};
        req_a.instance_row = 1;                     // 探针本地身份，批内唯一即可
        req_a.part_row = 0;
        req_a.geometry_id = geometry_->GetGeometryID();
        req_a.view_error_scale = 65536;             // 统一阈值档不用；相机档由探针覆写
        req_a.flags = hgl::graph::ssbo::kClusterWorkItemFlagHasLod;

        const hgl::graph::ClusterAbiResult build_a = BuildClusterWorkItem(
            geometry_->GetClusterData(), rows_a, pool_ranges_, req_a, wi_a_);
        if (!build_a.ok)
        {
            printf("[CUTPROBE] FAIL WorkItem(A)：%s\n", build_a.error ? build_a.error : "(no reason)");
            fflush(stdout);
            return false;
        }

        hgl::graph::ClusterGeometryPoolRows rows_b{};
        rows_b.cluster_meta_base = b_meta;
        rows_b.cluster_descriptor_base = b_desc;
        rows_b.cluster_group_base = b_grp;

        hgl::graph::ClusterWorkItemRequest req_b = req_a;
        req_b.part_row = 1;                         // 与 A 不同的 (instance,part)，供命中划分
        req_b.geometry_id = geometry2_->GetGeometryID();

        const hgl::graph::ClusterAbiResult build_b = BuildClusterWorkItem(
            geometry2_->GetClusterData(), rows_b, pool_ranges_, req_b, wi_b_);
        if (!build_b.ok)
        {
            printf("[CUTPROBE] FAIL WorkItem(B)：%s\n", build_b.error ? build_b.error : "(no reason)");
            fflush(stdout);
            return false;
        }

        printf("[CUTPROBE] pool: wiA cluster_first=%u group_first=%u desc_first=%u | "
               "wiB cluster_first=%u group_first=%u desc_first=%u\n",
               wi_a_.cluster_first, wi_a_.group_first, wi_a_.descriptor_first,
               wi_b_.cluster_first, wi_b_.group_first, wi_b_.descriptor_first);
        fflush(stdout);

        if ((wi_a_.cluster_first == 0 && wi_b_.cluster_first == 0) ||
            (wi_a_.group_first == 0 && wi_b_.group_first == 0))
        {
            printf("[CUTPROBE] FAIL pool: WorkItem 基址全为 0，未真正走共享池\n");
            fflush(stdout);
            return false;
        }

        return true;
    }

    // 与 ClusterCutProbe::RunCamera 同口径：输入 float 化后把 PixelScale() 压进 16.16 定点字段，
    // 这样批处理里 CPU oracle 与 GPU 解出的 px 逐位相同。
    static bool EncodeProbePx(const ClusterCameraParams &camera, uint32_t &out_px)
    {
        ClusterCameraParams p = camera;
        p.eye[0] = double(float(camera.eye[0]));
        p.eye[1] = double(float(camera.eye[1]));
        p.eye[2] = double(float(camera.eye[2]));
        p.scale = double(float(camera.scale));
        p.near_plane = double(float(camera.near_plane));

        bool overflowed = false;
        out_px = hgl::graph::EncodeViewErrorScale(p.PixelScale(), &overflowed);
        if (overflowed || out_px == 0)
        {
            printf("[CUTPROBE] FAIL px 编码无效（overflow=%d enc=%u）\n",
                   overflowed ? 1 : 0, out_px);
            fflush(stdout);
            return false;
        }
        return true;
    }

    // ── C3-3：两元素统一阈值批次（真实共享池非零基址 + 不串扰自证）────────────────
    void RunPoolUniformBatch()
    {
        hgl::ValueArray<hgl::ecs::ClusterCutProbeItem> items;
        hgl::ecs::ClusterCutProbeItem a{};
        a.clusters = &geometry_->GetClusterData();
        a.work_item = wi_a_;
        hgl::ecs::ClusterCutProbeItem b{};
        b.clusters = &geometry2_->GetClusterData();
        b.work_item = wi_b_;
        items.Add(a);
        items.Add(b);

        for (uint32_t i = 0; i < ladder_count_; ++i)
        {
            const float threshold = kThresholdLadder[i];
            hgl::ecs::ClusterCutProbeBatch batch{};
            const bool ok = probe_.RunUniformBatch(items, threshold, batch);

            printf("[CUTPROBE] thr=%-8.3f batch equal=%d total=%u part0=%u part1=%u "
                   "foreign=%u dup=%u diag=%u\n",
                   double(threshold), batch.equal ? 1 : 0, batch.gpu_total,
                   batch.items.GetCount() > 0 ? batch.items[0].gpu_selected : 0u,
                   batch.items.GetCount() > 1 ? batch.items[1].gpu_selected : 0u,
                   batch.foreign_rows, batch.duplicate_rows, batch.diag_illegal);
            fflush(stdout);

            if (!ok || !batch.equal)
            {
                printf("[CUTPROBE] FAIL batch thr=%.3f reason=%s\n",
                       double(threshold), batch.error ? batch.error : "(no reason)");
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            // 与单几何阶梯逐项一致：两几何同源 ⇒ 每段命中数都等于单跑值，总数是两倍
            if (batch.items.GetCount() != 2 ||
                batch.items[0].gpu_selected != ladder_gpu_[i] ||
                batch.items[1].gpu_selected != ladder_gpu_[i] ||
                batch.gpu_total != ladder_gpu_[i] * 2u)
            {
                printf("[CUTPROBE] FAIL batch thr=%.3f 命中数与单跑不一致（单跑=%u）\n",
                       double(threshold), ladder_gpu_[i]);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (batch.partition_sum != batch.gpu_total || batch.foreign_rows != 0 ||
                batch.duplicate_rows != 0 || batch.diag_illegal != 0 || batch.gpu_overflow != 0)
            {
                printf("[CUTPROBE] FAIL batch thr=%.3f 串扰自证 part=%llu total=%u foreign=%u dup=%u diag=%u ovf=%u\n",
                       double(threshold),
                       static_cast<unsigned long long>(batch.partition_sum), batch.gpu_total,
                       batch.foreign_rows, batch.duplicate_rows, batch.diag_illegal,
                       batch.gpu_overflow);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
        }

        // 偏移越界必须被拒（contract §4.2f）：把 group 段推到池容量之外再喂给探针
        hgl::ValueArray<hgl::ecs::ClusterCutProbeItem> bad;
        hgl::ecs::ClusterCutProbeItem oob = a;
        oob.work_item.group_first = pool_ranges_.group_capacity;   // 基址 + 数量必然越界
        hgl::ecs::ClusterCutProbeItem oob2 = b;
        bad.Add(oob);
        bad.Add(oob2);
        hgl::ecs::ClusterCutProbeBatch bad_batch{};
        if (probe_.RunUniformBatch(bad, kThresholdLadder[0], bad_batch))
        {
            printf("[CUTPROBE] FAIL 越界未被拒（group_first=%u capacity=%u）\n",
                   oob.work_item.group_first, pool_ranges_.group_capacity);
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        printf("[CUTPROBE] pool: 越界拒绝 ok（group_first=%u capacity=%u）：%s\n",
               oob.work_item.group_first, pool_ranges_.group_capacity,
               bad_batch.error ? bad_batch.error : "(no reason)");
        fflush(stdout);
    }

    void RunProbeOnce()
    {
        const auto &clusters = geometry_->GetClusterData();

        // C3-3：work item 由 BuildClusterWorkItem 从真实池偏移生成（含越界自证），不再手填 0

        const hgl::graph::ssbo::ClusterWorkItem &work_item = wi_a_;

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

            if (ladder_count_ < static_cast<uint32_t>(sizeof(ladder_gpu_) / sizeof(ladder_gpu_[0])))
            {
                ladder_gpu_[ladder_count_] = result.gpu_selected;
                ladder_tri_[ladder_count_] = result.cpu_triangles;
            }
            ++ladder_count_;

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

        RunPoolUniformBatch();
        if (probe_failed_)
            return;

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
        // C3-3：记下每例最终相机参数，循环后拿同一组参数跑两元素批次对拍
        ClusterCameraParams case_cams[8] = {};
        const char *case_names[8] = {};
        uint32_t case_gpu[8] = {};
        uint32_t case_n = 0;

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

            if (case_n < static_cast<uint32_t>(sizeof(case_cams) / sizeof(case_cams[0])))
            {
                case_cams[case_n] = cam;
                case_names[case_n] = c.name;
                case_gpu[case_n] = result.gpu_selected;
            }
            ++case_n;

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

        // ── C3-3：同一相机下两个非零基址的 work item 同批，逐 ID 对拍 + 不串扰自证 ──
        for (uint32_t i = 0; i < case_n; ++i)
        {
            uint32_t encoded_px = 0;
            if (!EncodeProbePx(case_cams[i], encoded_px))
            {
                probe_failed_ = true;
                return;
            }

            hgl::ValueArray<hgl::ecs::ClusterCutProbeItem> items;
            hgl::ecs::ClusterCutProbeItem ia{};
            ia.clusters = &geometry_->GetClusterData();
            ia.work_item = wi_a_;
            hgl::ecs::ClusterCutProbeItem ib{};
            ib.clusters = &geometry2_->GetClusterData();
            ib.work_item = wi_b_;
            // 两侧共用同一相机 ⇒ 同一 16.16 px；正交位与 RunCamera 同源
            const bool case_ortho = (case_cams[i].ortho != false);
            auto apply_px = [encoded_px, case_ortho](hgl::graph::ssbo::ClusterWorkItem &wi)
            {
                wi.view_error_scale = encoded_px;
                if (case_ortho)
                    wi.flags |= hgl::graph::ssbo::kClusterWorkItemFlagOrtho;
                else
                    wi.flags &= ~hgl::graph::ssbo::kClusterWorkItemFlagOrtho;
            };
            apply_px(ia.work_item);
            apply_px(ib.work_item);
            items.Add(ia);
            items.Add(ib);

            hgl::ecs::ClusterCutProbeBatch batch{};
            const bool bok = probe_.RunCameraBatch(items, case_cams[i], batch);

            printf("[CUTPROBE] cam-batch=%-13s equal=%d total=%u part0=%u part1=%u "
                   "foreign=%u dup=%u diag=%u\n",
                   case_names[i], batch.equal ? 1 : 0,
                   batch.gpu_total,
                   batch.items.GetCount() > 0 ? batch.items[0].gpu_selected : 0u,
                   batch.items.GetCount() > 1 ? batch.items[1].gpu_selected : 0u,
                   batch.foreign_rows, batch.duplicate_rows, batch.diag_illegal);
            fflush(stdout);

            if (!bok || !batch.equal || batch.items.GetCount() != 2 ||
                batch.items[0].gpu_selected != case_gpu[i] ||
                batch.items[1].gpu_selected != case_gpu[i] ||
                batch.gpu_total != case_gpu[i] * 2u ||
                batch.partition_sum != batch.gpu_total || batch.foreign_rows != 0 ||
                batch.duplicate_rows != 0 || batch.diag_illegal != 0 || batch.gpu_overflow != 0)
            {
                printf("[CUTPROBE] FAIL cam=%s-batch reason=%s part0=%u part1=%u total=%u（单跑=%u）\n",
                       case_names[i], batch.error ? batch.error : "(no reason)",
                       batch.items.GetCount() > 0 ? batch.items[0].gpu_selected : 0u,
                       batch.items.GetCount() > 1 ? batch.items[1].gpu_selected : 0u,
                       batch.gpu_total, case_gpu[i]);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
        }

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

        // 共享池通常在设备初始化时就绪；这里成功 ⇒ 池行在第 0/1 帧的 RenderBufferUpload
        // 里被 CopyToDevice，探针第 2 帧之后才 dispatch，读到的是已上传的真实数据。
        if (SetupSharedPool())
            pool_ready_ = true;

        return true;
    }

    void OnTick(double delta_time) override
    {
        (void)delta_time;

        if (probe_done_ || !geometry_ || !geometry2_)
            return;

        // 定帧保护：Tick() 在 OnTick 返回后用 std::exit(0) 结束进程，探针若从未跑起来
        // 会被静默判成“成功”⇒ 在最后一帧显式失败退出。
        if (example_perf_frames > 0 && GetCurrentFrame() >= example_perf_frames)
        {
            probe_done_ = true;
            probe_failed_ = true;
            g_probe_exit = 1;
            printf("[CUTPROBE] FAIL 探针未在定帧前完成（frames=%u pool_ready=%d retry=%d）\n",
                   GetCurrentFrame(), pool_ready_ ? 1 : 0, pool_retry_);
            fflush(stdout);
            std::exit(1);
        }

        if (!pool_ready_)
        {
            // OnInit 时池未就绪（registry 可能晚于应用初始化）⇒ 逐帧重试，成功后再等两帧让脏行上传
            if (!SetupSharedPool())
            {
                if (++pool_retry_ > 120)
                {
                    probe_done_ = true;
                    probe_failed_ = true;
                    g_probe_exit = 1;
                    printf("[CUTPROBE] FAIL 共享池准备失败（重试 %d 帧）\n", pool_retry_);
                    fflush(stdout);
                    std::exit(1);
                }
                return;
            }
            pool_ready_ = true;
            pool_set_frame_ = GetCurrentFrame();
            return;
        }

        // 等两帧：设备/队列首帧噪声不参与判定；池行必须已被上传 pass 搬运过
        if (GetCurrentFrame() < 2 || GetCurrentFrame() < pool_set_frame_ + 2)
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
