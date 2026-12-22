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

#include<hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/app/AppFramework.h>
#include <hgl/app/WorkManager.h>
#include <hgl/app/AppExit.h>
#include <hgl/scene/geo/GeometryVertexFormat.h>
#include <hgl/scene/geo/LoadGeometry.h>
#include <hgl/scene/geo/VKGeometry.h>
#include <hgl/scene/geo/ClusterSelectionBuilder.h>
#include <hgl/scene/geo/ClusterReferenceCut.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/ssbo/ClusterWorkItem.h>
#include <hgl/scene/ssbo/ClusterRows.h>
#include <hgl/ecs/support/cull/ClusterCutProbe.h>
#include <hgl/ecs/support/cull/ClusterSelectionSlot.h>
#include <hgl/ecs/support/cull/ClusterWorkItemGen.h>
#include <hgl/log/Log.h>
#include <hgl/scene/assets/ShaderLibrarySource.h>
#include <hgl/type/StdString.h>
#include <hgl/type/String.h>
#include <hgl/type/Smart.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/VKSemaphore.h>

#include "../../Shared/ExampleAppBase.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <cfloat>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    constexpr const char *kDefaultGeometry =
        "res/model/nordic_forest_rock_small_xjijbgx_raw.ModelAsset/"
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

    hgl::scene::GeometryVertexFormat MakeStandardFormat()
    {
        hgl::scene::GeometryVertexFormat gvf{
            {hgl::render::VertexSemantic::Position, VF_V3F},
            {hgl::render::VertexSemantic::TexCoord, VF_V2HF},
            {hgl::render::VertexSemantic::Normal,   VF_V2UN8},
        };
        return gvf;
    }

    hgl::scene::GeometryVertexFormat MakeColorFormat()
    {
        hgl::scene::GeometryVertexFormat gvf{
            {hgl::render::VertexSemantic::Position, VF_V3F},
            {hgl::render::VertexSemantic::TexCoord, VF_V2HF},
            {hgl::render::VertexSemantic::Normal,   VF_V2UN8},
            {hgl::render::VertexSemantic::Color,    VF_V4F},
        };
        return gvf;
    }

    // 列主序 TRS（绕 Z 偏航 + 绕 X 俯仰 + 一致缩放 + 平移），布局与 `LocalToWorldDataRef`
    // 的 `mats[row]`（16 float，列主序，步长 64B）逐位一致。§4.2g 只支持一致缩放/无切变：
    // 核与 CPU 参考都取 `length(col0)` 作缩放，切变会让两侧口径分叉。
    // 旋转轴刻意不平行于视线（Z-up、视点在 +Z）：纯偏航不改变组到视点的距离，测不出旋转。
    static void MakeL2WRow(float *m, double tx, double ty, double tz,
                           double yaw_rad, double pitch_rad, double scale)
    {
        const float q = float(scale);
        const float C = cosf(float(yaw_rad)), S = sinf(float(yaw_rad));
        const float c = cosf(float(pitch_rad)), s = sinf(float(pitch_rad));
        m[0] = C * q;       m[1] = S * q;       m[2] = 0.0f;     m[3] = 0.0f;
        m[4] = -S * c * q;  m[5] = C * c * q;   m[6] = s * q;    m[7] = 0.0f;
        m[8] = S * s * q;   m[9] = -C * s * q;  m[10] = c * q;   m[11] = 0.0f;
        m[12] = float(tx);  m[13] = float(ty);  m[14] = float(tz); m[15] = 1.0f;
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
    hgl::scene::Geometry *geometry_ = nullptr;
    // C3-3：第二个带 DAG 的 Geometry（默认与第一个同一资产文件），用来验证「真实共享池的
    // 非零基址 + 多 work item 同批不串扰」。两段池区间必须互不重叠。
    hgl::scene::Geometry *geometry2_ = nullptr;
    hgl::scene::ssbo::ClusterWorkItem wi_a_{};
    hgl::scene::ssbo::ClusterWorkItem wi_b_{};
    hgl::scene::ClusterPoolRanges pool_ranges_{};
    hgl::ecs::ClusterCutProbePool probe_pool_{};   // SetupSharedPool 定型的池口径（W5 在此基础上加 l2w 表）
    hgl::ecs::ClusterWorkItemGen gen_;             // W5：WorkItem 生成核（contract §4.2g）
    hgl::ValueArray<hgl::scene::ssbo::ClusterWorkItem> gen_rows_;   // W5：clean 跑生成的行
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
        geometry_ = hgl::scene::LoadGeometry(device, MakeStandardFormat(), path);
        if (!geometry_)
            geometry_ = hgl::scene::LoadGeometry(device, MakeColorFormat(), path);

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

        geometry2_ = hgl::scene::LoadGeometry(device, MakeStandardFormat(), path2);
        if (!geometry2_)
            geometry2_ = hgl::scene::LoadGeometry(device, MakeColorFormat(), path2);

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

        pool_ranges_.meta_capacity = pool->GetCapacity(::hgl::scene::GlobalSSBOType::ClusterMetaPool);
        pool_ranges_.descriptor_capacity = pool->GetCapacity(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool);
        pool_ranges_.group_capacity = pool->GetCapacity(::hgl::scene::GlobalSSBOType::ClusterGroupPool);
        if (pool_ranges_.meta_capacity == 0 || pool_ranges_.group_capacity == 0 ||
            pool_ranges_.descriptor_capacity == 0)
        {
            printf("[CUTPROBE] FAIL pool: 池容量读不到（meta=%u group=%u desc=%u）\n",
                   pool_ranges_.meta_capacity, pool_ranges_.group_capacity,
                   pool_ranges_.descriptor_capacity);
            fflush(stdout);
            return false;
        }

        const uint64_t addr_meta = pool->GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterMetaPool);
        const uint64_t addr_group = pool->GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterGroupPool);
        const uint64_t addr_desc = pool->GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterDescriptorPool);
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
        probe_pool_ = probe_pool;
        probe_.SetPoolSource(probe_pool);

        // ── WorkItem：只认 BuildClusterWorkItem 的口径（含区间越界自证）──
        hgl::scene::ClusterGeometryPoolRows rows_a{};
        rows_a.cluster_meta_base = a_meta;
        rows_a.cluster_descriptor_base = a_desc;
        rows_a.cluster_group_base = a_grp;

        hgl::scene::ClusterWorkItemRequest req_a{};
        req_a.instance_row = 1;                     // 探针本地身份，批内唯一即可
        req_a.part_row = 0;
        req_a.geometry_id = geometry_->GetGeometryID();
        req_a.view_error_scale = 65536;             // 统一阈值档不用；相机档由探针覆写
        req_a.flags = hgl::scene::ssbo::kClusterWorkItemFlagHasLod;

        const hgl::scene::ClusterAbiResult build_a = BuildClusterWorkItem(
            geometry_->GetClusterData(), rows_a, pool_ranges_, req_a, wi_a_);
        if (!build_a.ok)
        {
            printf("[CUTPROBE] FAIL WorkItem(A)：%s\n", build_a.error ? build_a.error : "(no reason)");
            fflush(stdout);
            return false;
        }

        hgl::scene::ClusterGeometryPoolRows rows_b{};
        rows_b.cluster_meta_base = b_meta;
        rows_b.cluster_descriptor_base = b_desc;
        rows_b.cluster_group_base = b_grp;

        hgl::scene::ClusterWorkItemRequest req_b = req_a;
        req_b.part_row = 1;                         // 与 A 不同的 (instance,part)，供命中划分
        req_b.geometry_id = geometry2_->GetGeometryID();

        const hgl::scene::ClusterAbiResult build_b = BuildClusterWorkItem(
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
        out_px = hgl::scene::EncodeViewErrorScale(p.PixelScale(), &overflowed);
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
        if (!RunSubmissionEvidenceCase())
        {
            probe_failed_ = true;
            return;
        }

        const auto &clusters = geometry_->GetClusterData();

        // C3-3：work item 由 BuildClusterWorkItem 从真实池偏移生成（含越界自证），不再手填 0

        const hgl::scene::ssbo::ClusterWorkItem &work_item = wi_a_;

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

        RunCameraBoundaryCase();
        if (probe_failed_)
            return;

        // W7（contract §6.23）：语义阈值矩阵 + terminal/error_used 覆盖 + 远观/贴脸相机两点
        RunThresholdMatrixCase(clusters, work_item);
        if (probe_failed_)
            return;

        // W5（contract §4.2g）：生成核 + 逐实例 L2W 多实例，必须走在最后（它会改探针的池口径）
        RunWorkItemGenCase(clusters);
        if (probe_failed_)
            return;

        printf("[CUTPROBE] PASS（%u 档阈值，GPU 与 CPU 逐 ID 相等且三角形数单调不增）\n",
               static_cast<uint32_t>(sizeof(kThresholdLadder) / sizeof(kThresholdLadder[0])));
        fflush(stdout);
    }

    bool RunSubmissionEvidenceCase()
    {
        auto *device = GetGraphicsContext()->GetDevice();
        hgl::AutoDelete<hgl::render::vulkan::Queue> queue(device->CreateQueue("ClusterCutProbe.Evidence", 2));
        hgl::AutoDelete<Semaphore> gate(device->CreateTimelineSemaphore("ClusterCutProbe.Evidence.Gate"));
        if (!queue || !gate)
        {
            GLogError(u8"[CUTPROBE] submission evidence: queue or timeline creation failed");
            return false;
        }

        const VkCommandBuffer cmd = device->CreateCommandBuffer("ClusterCutProbe.Evidence.Cmd");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
        if (cmd == VK_NULL_HANDLE || vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS ||
            vkEndCommandBuffer(cmd) != VK_SUCCESS)
        {
            GLogError(u8"[CUTPROBE] submission evidence: command recording failed");
            return false;
        }

        const SemaphoreSubmit wait = SemaphoreSubmit::Wait(gate, 1, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
        bool submitted = true;
        GpuSubmissionToken tokens[3]{};
        for (uint64_t serial = 1; serial <= 2; ++serial)
        {
            if (!queue->Submit(&cmd, 1, &wait, 1, nullptr, 0, &tokens[serial - 1]) ||
                !tokens[serial - 1].IsValid())
            {
                submitted = false;
                break;
            }
        }

        hgl::ecs::ClusterSelectionSlot selection;
        hgl::ecs::ClusterSelectionSlot invalid_selection;
        hgl::ecs::ClusterSelectionSlot diag_selection;
        hgl::ecs::ClusterSelectionPrepareInput input{};
        input.candidate_count = 2;
        input.work_item_capacity = 2;
        input.max_cluster_count = 4;
        input.max_group_count = 2;
        input.params.selected_capacity = 8;
        input.params.nf_stride = 2;
        input.params.work_item_count = 2;
        AnsiString slot_error;
        const auto bind_slot = [&](hgl::ecs::ClusterSelectionSlot &slot)
        {
            return slot.Prepare(input, {4, 2}, slot_error)
                && slot.MarkRecording(cmd, slot_error)
                && slot.MarkRecorded(slot_error)
                && slot.BindSubmission(tokens[0], slot_error);
        };
        bool slot_ok = submitted && bind_slot(selection) && bind_slot(invalid_selection)
            && bind_slot(diag_selection);
        ssbo::ClusterSelectionHeader header{};
        header.selected_count = 4;
        header.work_item_count = 1;
        header.stage = ssbo::kClusterStageReady;
        const uint32_t diag[4] = {2, 0, 0, 0};
        if (slot_ok)
        {
            slot_ok = !selection.ApplyFinalize(header, diag, slot_error)
                && selection.GetState() == hgl::ecs::ClusterSelectionSlotState::Submitted
                && !selection.TryRetire(*queue, slot_error);
            invalid_selection.Invalidate("in-flight test");
            slot_ok = slot_ok && invalid_selection.HasInFlightSubmission()
                && !invalid_selection.ResetInvalid(slot_error)
                && !invalid_selection.TryRetire(*queue, slot_error)
                && invalid_selection.GetSubmissionToken().submit_serial == tokens[0].submit_serial;
        }

        const bool blocked = submitted && queue->GetSubmitCount() == 2 &&
            !queue->IsSubmissionComplete(1, 0) && !queue->IsSubmissionComplete(2, 1) &&
            !queue->IsSubmissionComplete(tokens[0]) &&
            !queue->IsSubmissionComplete(tokens[1]);
        VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        signal.semaphore = static_cast<VkSemaphore>(*gate);
        signal.value = 1;
        if (vkSignalSemaphore(device->GetDevice(), &signal) != VK_SUCCESS ||
            (queue->GetSubmitCount() != 0 && !queue->WaitLastSubmitFence()))
        {
            GLogError(u8"[CUTPROBE] submission evidence: completion unproven");
            queue.Discard();
            gate.Discard();
            return false;
        }
        if (slot_ok)
        {
            slot_ok = selection.TryRetire(*queue, slot_error)
                && selection.ApplyFinalize(header, diag, slot_error);
            header.work_item_count = 0;
            slot_ok = slot_ok && selection.ApplyFinalize(header, diag, slot_error);
            header.work_item_count = 2;
            slot_ok = slot_ok && selection.ApplyFinalize(header, diag, slot_error);
            header.work_item_count = 3;
            slot_ok = slot_ok && !selection.ApplyFinalize(header, diag, slot_error)
                && selection.IsInvalid()
                && selection.ResetInvalid(slot_error);
            slot_ok = slot_ok && invalid_selection.TryRetire(*queue, slot_error)
                && invalid_selection.IsInvalid() && !invalid_selection.HasInFlightSubmission()
                && invalid_selection.ResetInvalid(slot_error)
                && invalid_selection.Prepare(input, {4, 2}, slot_error);
            header.work_item_count = 1;
            const uint32_t bad_diag[4] = {0, 1, 0, 0};
            slot_ok = slot_ok && diag_selection.TryRetire(*queue, slot_error)
                && !diag_selection.ApplyFinalize(header, bad_diag, slot_error)
                && diag_selection.IsInvalid() && diag_selection.ResetInvalid(slot_error);
            header.overflow_flags = ssbo::kClusterOverflowSelected;
            slot_ok = slot_ok && bind_slot(diag_selection)
                && diag_selection.TryRetire(*queue, slot_error)
                && !diag_selection.ApplyFinalize(header, diag, slot_error)
                && diag_selection.IsInvalid() && diag_selection.ResetInvalid(slot_error);
            header.overflow_flags = 0;
            header.stage = ssbo::kClusterStageVisibleDone;
            slot_ok = slot_ok && bind_slot(diag_selection)
                && diag_selection.TryRetire(*queue, slot_error)
                && !diag_selection.ApplyFinalize(header, diag, slot_error)
                && diag_selection.IsInvalid() && diag_selection.ResetInvalid(slot_error);
        }
        if (!slot_ok)
        {
            GLogError(u8"[CUTPROBE] selection slot lifecycle failed: %s", slot_error.c_str());
            return false;
        }
        if (!blocked || !queue->IsSubmissionComplete(1, 0) ||
            !queue->IsSubmissionComplete(2, 1) ||
            !queue->IsSubmissionComplete(tokens[0]) || !queue->IsSubmissionComplete(tokens[1]) ||
            queue->IsSubmissionComplete(1, 1) || queue->IsSubmissionComplete(2, 0))
        {
            GLogError(u8"[CUTPROBE] submission evidence: invalid in-flight serial/slot result");
            return false;
        }
        {
            GpuSubmissionToken bad = tokens[0];
            bad.queue_instance = 0;
            const bool bad_queue = queue->IsSubmissionComplete(bad);
            bad = tokens[0];
            bad.device_generation++;
            const bool bad_device = queue->IsSubmissionComplete(bad);
            bad = tokens[0];
            bad.fence_index = 1;
            const bool bad_fence = queue->IsSubmissionComplete(bad);
            bad = tokens[0];
            bad.submit_serial = 0;
            const bool bad_serial = queue->IsSubmissionComplete(bad);
            if (bad_queue || bad_device || bad_fence || bad_serial)
            {
                GLogError(u8"[CUTPROBE] submission evidence: token identity not enforced");
                return false;
            }
        }
        if (!queue->Submit(&cmd, 1, nullptr, 0, nullptr, 0, &tokens[2]) ||
            !tokens[2].IsValid())
        {
            GLogError(u8"[CUTPROBE] submission evidence: reuse submit failed");
            return false;
        }
        if (!queue->WaitLastSubmitFence())
        {
            GLogError(u8"[CUTPROBE] submission evidence: reuse completion unproven");
            queue.Discard();
            return false;
        }
        if (!queue->IsSubmissionComplete(1, 0) || queue->IsSubmissionComplete(1, 1) ||
            !queue->IsSubmissionComplete(3, 0) ||
            queue->IsSubmissionComplete(0, 0) || queue->IsSubmissionComplete(4, 1) ||
            queue->IsSubmissionComplete(1, 2) ||
            !queue->WaitSubmissionComplete(tokens[2], 0) ||
            !queue->WaitSubmissionComplete(tokens[0], 0))
        {
            GLogError(u8"[CUTPROBE] submission evidence: invalid recycled fence result");
            return false;
        }
        GLogInfo(u8"[CUTPROBE] submission evidence: two-slot fence reuse + immutable token verified");
        return true;
    }

    bool RunStreamLifecycleCase(const hgl::ecs::ClusterWorkItemGenInput &a,
                                const hgl::ecs::ClusterWorkItemGenInput &b)
    {
        auto *device = GetGraphicsContext()->GetDevice();
        hgl::AutoDelete<hgl::render::vulkan::Queue> queue(device->CreateQueue("ClusterCutProbe.StreamLifecycle", 2));
        hgl::AutoDelete<hgl::render::vulkan::Queue> other(device->CreateQueue("ClusterCutProbe.StreamOther", 1));
        hgl::AutoDelete<Semaphore> gate(device->CreateTimelineSemaphore("ClusterCutProbe.StreamGate"));
        if (!queue || !other || !gate)
            return false;

        constexpr uint32_t slots[2] = {5, 6};
        const hgl::ecs::ClusterWorkItemGenInput *inputs[2] = {&a, &b};
        hgl::AutoDelete<CommandBuffer> cmd_a(device->CreateComputeCommandBuffer("ClusterCutProbe.StreamA"));
        hgl::AutoDelete<CommandBuffer> cmd_b(device->CreateComputeCommandBuffer("ClusterCutProbe.StreamB"));
        CommandBuffer *cmds[2] = {cmd_a, cmd_b};
        bool recording[2] = {false, false};
        bool submitted[2] = {false, false};
        bool ok = cmds[0] && cmds[1];
        const SemaphoreSubmit wait = SemaphoreSubmit::Wait(gate, 1, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);

        for (int i = 0; i < 2 && ok; ++i)
        {
            ok = gen_.StreamPrepare(slots[i], *inputs[i]) &&
                 cmds[i]->Begin() &&
                 (recording[i] = gen_.StreamRecord(slots[i], cmds[i]));
            if (!ok)
                break;
            if (i == 0)
                ok = gen_.StreamPrepare(slots[1], b) && !gen_.StreamRecord(slots[1], cmds[0]);
            ok = ok && !gen_.StreamPrepare(slots[i], *inputs[i]) && !gen_.StreamRelease() &&
                 (i != 0 || !gen_.StreamSubmit(slots[i], *queue, cmds[1], &wait, 1, nullptr, 0).IsSubmitted()) &&
                 cmds[i]->End();
            if (ok && i == 0)
            {
                ok = gen_.StreamCancel(slots[i]);
                if (ok)
                {
                    recording[i] = false;
                    ok = gen_.StreamPrepare(slots[i], *inputs[i]) &&
                         cmds[i]->Begin() &&
                         (recording[i] = gen_.StreamRecord(slots[i], cmds[i])) &&
                         cmds[i]->End();
                }
            }
            if (ok)
            {
                submitted[i] = gen_.StreamSubmit(slots[i], *queue, cmds[i], &wait, 1, nullptr, 0).IsSubmitted();
                ok = submitted[i];
                if (submitted[i])
                    recording[i] = false;
            }
        }
        if (ok)
        {
            hgl::ecs::ClusterWorkItemGenResult pending;
            ok = !gen_.StreamPrepare(slots[0], a) && !gen_.StreamRelease() &&
                 !gen_.StreamReadback(slots[0], pending) &&
                 !gen_.StreamTryRetire(slots[0], *other) &&
                 !gen_.StreamTryRetire(slots[0], *queue) &&
                 !gen_.StreamTryRetire(slots[1], *queue);
        }

        VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        signal.semaphore = static_cast<VkSemaphore>(*gate);
        signal.value = 1;
        if (vkSignalSemaphore(device->GetDevice(), &signal) != VK_SUCCESS ||
            (queue->GetSubmitCount() != 0 && !queue->WaitLastSubmitFence()))
        {
            GLogError(u8"[CUTPROBE] stream lifecycle: completion unproven");
            queue.Discard();
            gate.Discard();
            return false;
        }
        for (int i = 0; i < 2; ++i)
        {
            if (recording[i] && !gen_.StreamCancel(slots[i]))
                ok = false;
            if (submitted[i] && !gen_.StreamTryRetire(slots[i], *queue))
                ok = false;
        }
        if (ok)
        {
            hgl::ecs::ClusterWorkItemGenResult ra, rb;
            ok = gen_.StreamReadback(slots[0], ra) && gen_.StreamReadback(slots[1], rb) &&
                 gen_.StreamPrepare(slots[0], a) && gen_.StreamPrepare(slots[1], b) &&
                 gen_.StreamRelease();
        }
        if (!ok)
        {
            GLogError(u8"[CUTPROBE] stream lifecycle: guard or retirement failed");
        }
        else
        {
            GLogInfo(u8"[CUTPROBE] stream lifecycle: two in-flight slots guarded and retired");
        }
        return ok;
    }

    bool RunStreamTimeoutRecoveryCase(const hgl::ecs::ClusterWorkItemGenInput &in)
    {
        auto *device = GetGraphicsContext()->GetDevice();
        hgl::AutoDelete<hgl::render::vulkan::Queue> queue(device->CreateQueue("ClusterCutProbe.TimeoutBlocker", 1));
        hgl::AutoDelete<Semaphore> gate(device->CreateTimelineSemaphore("ClusterCutProbe.TimeoutGate"));
        if (!queue || !gate)
            return false;

        const VkCommandBuffer cmd = device->CreateCommandBuffer("ClusterCutProbe.Timeout.Cmd");
        VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (cmd == VK_NULL_HANDLE || vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS ||
            vkEndCommandBuffer(cmd) != VK_SUCCESS)
            return false;
        const SemaphoreSubmit wait = SemaphoreSubmit::Wait(gate, 1, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
        if (!queue->Submit(&cmd, 1, &wait, 1, nullptr, 0))
            return false;

        constexpr uint32_t slot = 7;
        hgl::ecs::ClusterWorkItemGenResult result;
        const bool rejected = !gen_.StreamRun(slot, in, result);
        const bool protected_slot = rejected && !gen_.StreamWaitOwned(slot, 0) &&
                                    !gen_.StreamPrepare(slot, in) && !gen_.StreamRelease();
        const bool run_rejected = !gen_.Run(in, result);
        const bool protected_run = run_rejected && !gen_.Run(in, result) && !gen_.RunWaitPending(0);

        VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
        signal.semaphore = static_cast<VkSemaphore>(*gate);
        signal.value = 1;
        if (vkSignalSemaphore(device->GetDevice(), &signal) != VK_SUCCESS ||
            !queue->WaitLastSubmitFence())
        {
            GLogError(u8"[CUTPROBE] stream timeout: blocker completion unproven");
            queue.Discard();
            gate.Discard();
            return false;
        }

        const bool recovered = rejected && gen_.StreamWaitOwned(slot, 5ull * HGL_NANO_SEC_PER_SEC);
        const bool run_recovered = run_rejected && gen_.RunWaitPending(5ull * HGL_NANO_SEC_PER_SEC);
        const bool ok = protected_slot && protected_run && recovered && run_recovered &&
                        gen_.StreamReadback(slot, result) && gen_.StreamPrepare(slot, in) &&
                        gen_.StreamRelease() && gen_.Run(in, result);
        if (!ok)
        {
            GLogError(u8"[CUTPROBE] stream timeout: recovery failed");
            return false;
        }
        GLogInfo(u8"[CUTPROBE] stream timeout: retained queue recovered after fence");
        return true;
    }

    void RunCameraBoundaryCase()
    {
        using namespace hgl::scene;
        ClusterGeometryData dag;
        dag.metas.Resize(2);
        dag.bounds.Resize(2);
        dag.descriptors.Resize(2);
        dag.groups.Resize(2);
        dag.members.Resize(2);
        dag.leaf_ids.Resize(1);
        for (int i = 0; i < 2; ++i)
        {
            dag.metas[i] = {};
            dag.descriptors[i] = {};
            dag.groups[i] = {};
            dag.members[i] = {};
            dag.metas[i].owner_group = uint32_t(i);
            dag.metas[i].refined_group = i == 0 ? ~0u : 0u;
            ssbo::SetClusterDepthFlags(dag.metas[i], uint32_t(i), i == 0 ? ssbo::kClusterFlagLeaf : 0u);
            dag.descriptors[i].packed_counts = 3u | (uint32_t(i == 0 ? 10 : 1) << 8);
            dag.groups[i].member_first = uint32_t(i);
            dag.groups[i].member_count = 1;
            dag.groups[i].depth = i;
            dag.members[i].cluster_index = uint32_t(i);
        }
        dag.groups[0].error_ext = hgl::math::Vector4f(5.0f, 0, 0, 0);
        dag.groups[1].error_ext = hgl::math::Vector4f(FLT_MAX, 0, 0, 0);
        dag.groups[1].flags = ssbo::kClusterGroupFlagTerminal;
        dag.leaf_ids[0].cluster_index = 0;
        dag.max_depth = 1;

        ssbo::ClusterWorkItem wi{};
        wi.cluster_count = 2;
        wi.group_count = 2;
        wi.flags = ssbo::kClusterWorkItemFlagHasLod;
        ClusterCameraParams cam{};
        cam.forward[2] = -1.0;
        cam.near_plane = 1.0;
        cam.proj11 = 1.0;
        cam.viewport_height = 2.0;
        cam.pixel_threshold = 1000000.0f;
        const hgl::ecs::ClusterCutProbePool previous = probe_.GetPoolSource();
        probe_.SetPoolSource({});

        auto check = [&](const char *name, const uint32_t expected_triangles)
        {
            hgl::ecs::ClusterCutProbeResult result;
            if (!probe_.RunCamera(dag, wi, cam, result, true) || !result.equal
                || !result.cpu_valid || result.cpu_triangles != expected_triangles
                || result.gpu_diag_illegal != 0)
            {
                GLogError(u8"[CUTPROBE] 相机边界 %s 失败: %s", name,
                          result.error ? result.error : "结果不符");
                probe_failed_ = true;
            }
        };
        dag.groups[0].center_radius = hgl::math::Vector4f(0.8f, 0, -1.0f, 0.125f);
        check("off-axis", 10);
        dag.groups[0].center_radius.z = -1.125f;
        check("near-tangent", 10);
        dag.groups[0].center_radius.z = -1.0625f;
        check("near-inside", 10);
        dag.groups[0].center_radius.z = -1.12500011920928955078125f;
        check("near-rounding-guard", 10);
        dag.groups[0].center_radius.z = -1.1875f;
        check("near-outside", 1);
        cam.forward[0] = -1.0;
        cam.forward[2] = 0.0;
        dag.groups[0].center_radius = hgl::math::Vector4f(-1.0f, 0.8f, 0, 0.125f);
        check("rotated", 10);
        cam.forward[0] = -0.6;
        cam.forward[2] = -0.8;
        dag.groups[0].center_radius = hgl::math::Vector4f(-0.6f, 0.8f, -0.8f, 0.125f);
        check("rotated-diagonal", 10);
        cam.forward[0] = 0.0;
        cam.forward[2] = -1.0;
        dag.groups[0].center_radius = hgl::math::Vector4f(0, 0, -2.0f, 0);
        cam.pixel_threshold = 2.5f;
        check("threshold-equal", 1);
        cam.pixel_threshold = 2.0f;
        check("threshold-below", 10);
        float matrix[16] = { 1, 0, 0, 0, 0, 3, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1 };
        hgl::ecs::ClusterCutProbePool matrix_pool{};
        matrix_pool.l2w = matrix;
        matrix_pool.l2w_rows = 1;
        probe_.SetPoolSource(matrix_pool);
        cam.ortho = true;
        cam.pixel_threshold = 15.0f;
        check("nonuniform-scale", 10);
        matrix[4] = 4;
        matrix[5] = 1;
        cam.pixel_threshold = 20.0f;
        check("shear", 10);
        matrix[4] = 0;
        matrix[0] = -1;
        cam.pixel_threshold = 8.0f;
        check("reflection", 10);
        matrix[0] = 1e20f;
        matrix[5] = 1e20f;
        matrix[10] = 1e20f;
        cam.pixel_threshold = 3e20f;
        check("large-scale", 10);
        probe_.SetPoolSource(previous);
        if (!probe_failed_)
            GLogInfo(u8"[CUTPROBE] 相机近平面和像素阈值边界通过");
    }

    // ── C3-2 相机梯度（contract §4.2f）：GPU 三核（NF→闭包→cut）与 CPU 参考相机 cut 对拍 ──
    void RunCameraProbeOnce(const ClusterGeometryData &clusters,
                            const hgl::scene::ssbo::ClusterWorkItem &work_item)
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
            const hgl::scene::ssbo::ClusterGroupRow &row = clusters.groups[g];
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
            cam.forward[2] = -1.0;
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
            auto apply_px = [encoded_px, case_ortho](hgl::scene::ssbo::ClusterWorkItem &wi)
            {
                wi.view_error_scale = encoded_px;
                if (case_ortho)
                    wi.flags |= hgl::scene::ssbo::kClusterWorkItemFlagOrtho;
                else
                    wi.flags &= ~hgl::scene::ssbo::kClusterWorkItemFlagOrtho;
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

    // ── W7（contract §6.23）：运行时阈值矩阵 + 远观/贴脸相机两点 ─────────────────────
    // §6.23 原本由离线 oracle（`src/Tools/GLTFConvert/lod/ClusterLodOracle.cpp`）在构建期执行；
    // 这里把**同一套阈值集合**搬到真机 GPU 三核 + CPU 参考上再跑一遍：两侧实现独立，只在
    // 「逐 ID 集合相等 + 合法替代自证 + 覆盖界 + 单调性」上互相印证（第 6 项验收要求）。
    //
    // error_used 不落文件（§3.1 无该字段、§6.19 注），它的运行时等价物是**最大有限跃变误差
    // emax**：由 §6.12（误差沿精炼链不减）知 `T >= emax` ⇒ 全部非 terminal 组 ¬NF ⇒
    // cut 恰为 terminal 集，故 `T == emax` 与 `T == FLT_MAX*0.5` 两档都必须命中 tri_lowest，
    // 这就是 §6.19 预算等式在运行时侧的形态；terminal 集与全叶集的三角形数/个数在此
    // **独立重算**（不取参考 cut 自报的界），用来同时钉住 `tri_leaf`/`tri_lowest` 两个界。
    void RunThresholdMatrixCase(const ClusterGeometryData &clusters,
                                const hgl::scene::ssbo::ClusterWorkItem &work_item)
    {
        auto cluster_tri = [&clusters](uint32_t c) -> uint64_t
        {
            return (clusters.descriptors[int(c)].packed_counts >> 8) & 0xFFu;
        };

        hgl::ValueArray<double> depth_err;   // 下标 = depth，值 = 该层最大有限跃变误差
        double emax = 0.0;
        bool zero_error = false;
        uint64_t tri_terminal = 0, cnt_terminal = 0;
        uint64_t tri_leaf_all = 0, cnt_leaf_all = 0;

        for (int g = 0; g < clusters.groups.GetCount(); ++g)
        {
            const hgl::scene::ssbo::ClusterGroupRow &row = clusters.groups[int(g)];
            if (uint64_t(row.member_first) + row.member_count > uint64_t(clusters.members.GetCount()))
            {
                printf("[CUTPROBE] FAIL 6.23 成员区间越界 group=%d\n", g);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }

            uint64_t gt = 0, gc = 0;
            for (uint32_t k = 0; k < row.member_count; ++k)
            {
                const uint32_t c = clusters.members[int(row.member_first + k)].cluster_index;
                if (int(c) >= clusters.descriptors.GetCount())
                {
                    printf("[CUTPROBE] FAIL 6.23 描述符越界 group=%d cluster=%u\n", g, c);
                    fflush(stdout);
                    probe_failed_ = true;
                    return;
                }
                gt += cluster_tri(c);
                ++gc;
            }

            if ((row.flags & ssbo::kClusterGroupFlagTerminal) != 0)
            {
                tri_terminal += gt;
                cnt_terminal += gc;
                continue;               // terminal 的 error 是 FLT_MAX 标记，不参与阈值标定
            }

            const double e = double(row.error_ext.x);
            if (!(e >= 0.0) || !(e < double(FLT_MAX)))
                continue;
            zero_error |= (e == 0.0);
            const int d = (row.depth > 0) ? int(row.depth) : 0;
            while (int(depth_err.GetCount()) <= d)
                depth_err.Add(0.0);
            if (e > depth_err[d])
                depth_err[d] = e;
            if (e > emax)
                emax = e;
        }

        for (int i = 0; i < clusters.leaf_ids.GetCount(); ++i)
        {
            const uint32_t c = clusters.leaf_ids[int(i)].cluster_index;
            if (int(c) >= clusters.descriptors.GetCount())
            {
                printf("[CUTPROBE] FAIL 6.23 叶 ID 越界 idx=%d cluster=%u\n", i, c);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            tri_leaf_all += cluster_tri(c);
            ++cnt_leaf_all;
        }

        if (int(depth_err.GetCount()) < 2 || emax <= 0.0 || tri_terminal == 0 || tri_leaf_all == 0)
        {
            printf("[CUTPROBE] FAIL 6.23 资产分层不足（depths=%d emax=%.6f tri_terminal=%llu tri_leaf=%llu）\n",
                   int(depth_err.GetCount()), emax,
                   static_cast<unsigned long long>(tri_terminal),
                   static_cast<unsigned long long>(tri_leaf_all));
            fflush(stdout);
            probe_failed_ = true;
            return;
        }

        // 阈值集合：{0} ∪ 每层 derr 的 {v*0.999, v, v*1.001} ∪ {emax 三件} ∪ {FLT_MAX*0.5}
        // 升序插入即去重（与离线 oracle 的 sort+unique 同结果）。
        hgl::ValueArray<float> thr;
        auto add_thr = [&thr](float v)
        {
            if (!(v >= 0.0f) || v >= FLT_MAX)
                return;
            int pos = 0;
            while (pos < int(thr.GetCount()) && thr[pos] < v)
                ++pos;
            if (pos < int(thr.GetCount()) && thr[pos] == v)
                return;
            thr.Insert(pos, v);
        };
        add_thr(0.0f);
        for (int d = 0; d < int(depth_err.GetCount()); ++d)
        {
            const double v = depth_err[d];
            if (v <= 0.0)
                continue;
            add_thr(float(v * 0.999));
            add_thr(float(v));
            add_thr(float(v * 1.001));
        }
        add_thr(float(emax * 0.999));
        add_thr(float(emax));
        add_thr(float(emax * 1.001));
        add_thr(FLT_MAX * 0.5f);

        const float emax_f = float(emax);
        uint32_t strict = 0;             // 相邻档严格下降次数；全 0 ⇒ 矩阵没有判定力
        uint32_t prev_tri = 0;
        bool ladder_first = true;

        for (int i = 0; i < int(thr.GetCount()); ++i)
        {
            const float t = thr[i];
            hgl::ecs::ClusterCutProbeResult r{};
            const bool ok = probe_.Run(clusters, work_item, t, r);

            printf("[CUTPROBE] 6.23 thr=%-12.6g equal=%d cpu=%u gpu=%u tri=%u low=%llu leaf=%llu "
                   "hole=%u dup=%u mism=%u flips=%u\n",
                   double(t), r.equal ? 1 : 0, r.cpu_selected, r.gpu_selected, r.cpu_triangles,
                   static_cast<unsigned long long>(r.tri_lowest),
                   static_cast<unsigned long long>(r.tri_leaf),
                   r.hole_leaves, r.duplicate_leaves, r.substitute_mismatches, r.closure_flips);
            fflush(stdout);

            if (!ok || !r.equal || r.missing != 0 || r.extra != 0 || r.descriptor_mismatch != 0)
            {
                printf("[CUTPROBE] FAIL 6.23 thr=%g 对拍 missing=%u extra=%u desc=%u reason=%s\n",
                       double(t), r.missing, r.extra, r.descriptor_mismatch,
                       r.error ? r.error : "(no reason)");
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            // 统一阈值天然满足 §6.12 前缀形状 ⇒ 闭包恒为 no-op（§6.22）
            if (!r.cpu_valid || r.hole_leaves != 0 || r.duplicate_leaves != 0 ||
                r.substitute_mismatches != 0 || r.closure_flips != 0)
            {
                printf("[CUTPROBE] FAIL 6.23 thr=%g 合法替代自证 valid=%d hole=%u dup=%u mism=%u flips=%u\n",
                       double(t), r.cpu_valid ? 1 : 0, r.hole_leaves, r.duplicate_leaves,
                       r.substitute_mismatches, r.closure_flips);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            // 参考 cut 自报的覆盖界必须等于本例独立重算的两个界
            if (r.tri_leaf != tri_leaf_all || r.tri_lowest != tri_terminal)
            {
                printf("[CUTPROBE] FAIL 6.23 thr=%g 覆盖界不符 ref=[%llu,%llu] own=[%llu,%llu]\n",
                       double(t),
                       static_cast<unsigned long long>(r.tri_lowest),
                       static_cast<unsigned long long>(r.tri_leaf),
                       static_cast<unsigned long long>(tri_terminal),
                       static_cast<unsigned long long>(tri_leaf_all));
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (uint64_t(r.cpu_triangles) < r.tri_lowest || uint64_t(r.cpu_triangles) > r.tri_leaf)
            {
                printf("[CUTPROBE] FAIL 6.23 thr=%g tri=%u 不在 [%llu, %llu]\n",
                       double(t), r.cpu_triangles,
                       static_cast<unsigned long long>(r.tri_lowest),
                       static_cast<unsigned long long>(r.tri_leaf));
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (!ladder_first)
            {
                if (r.cpu_triangles > prev_tri)
                {
                    printf("[CUTPROBE] FAIL 6.23 单调性：thr=%g tri=%u > 上一档 %u\n",
                           double(t), r.cpu_triangles, prev_tri);
                    fflush(stdout);
                    probe_failed_ = true;
                    return;
                }
                if (r.cpu_triangles < prev_tri)
                    ++strict;
            }
            prev_tri = r.cpu_triangles;
            ladder_first = false;

            if (t == 0.0f && !zero_error)
            {
                // 全部非 terminal 组误差为正 ⇒ T=0 必落在全叶表示
                if (uint64_t(r.cpu_selected) != cnt_leaf_all ||
                    uint64_t(r.cpu_triangles) != tri_leaf_all)
                {
                    printf("[CUTPROBE] FAIL 6.23 T=0 未落到全叶 sel=%u(应%llu) tri=%u(应%llu)\n",
                           r.cpu_selected, static_cast<unsigned long long>(cnt_leaf_all),
                           r.cpu_triangles, static_cast<unsigned long long>(tri_leaf_all));
                    fflush(stdout);
                    probe_failed_ = true;
                    return;
                }
            }
            if (t == FLT_MAX * 0.5f || t == emax_f)
            {
                if (uint64_t(r.cpu_selected) != cnt_terminal ||
                    uint64_t(r.cpu_triangles) != tri_terminal)
                {
                    printf("[CUTPROBE] FAIL 6.23 thr=%g 未命中 terminal 集 sel=%u(应%llu) tri=%u(应%llu)\n",
                           double(t), r.cpu_selected, static_cast<unsigned long long>(cnt_terminal),
                           r.cpu_triangles, static_cast<unsigned long long>(tri_terminal));
                    fflush(stdout);
                    probe_failed_ = true;
                    return;
                }
            }
        }

        if (strict == 0)
        {
            printf("[CUTPROBE] FAIL 6.23 阈值矩阵无判定力（%d 档三角形数全等）\n",
                   int(thr.GetCount()));
            fflush(stdout);
            probe_failed_ = true;
            return;
        }

        printf("[CUTPROBE] 6.23: %d 档全绿 strict=%d tri_leaf=%llu tri_lowest=%llu emax=%.6f budget=emax\n",
               int(thr.GetCount()), strict,
               static_cast<unsigned long long>(tri_leaf_all),
               static_cast<unsigned long long>(tri_terminal), emax);
        fflush(stdout);

        // 相机两点（常量与离线 oracle 逐字一致）：远观 rmax*100 / pixel 1e6，贴脸 rmax*0.05 / pixel 1
        double rmax = 0.0;
        for (int g = 0; g < clusters.groups.GetCount(); ++g)
        {
            const Vector4f &cr = clusters.groups[int(g)].center_radius;
            const double cx = double(cr.x), cy = double(cr.y), cz = double(cr.z);
            double r = double(cr.w);
            if (r < 0.0)
                r = -r;
            const double dist = std::sqrt(cx * cx + cy * cy + cz * cz);
            if (dist + r > rmax)
                rmax = dist + r;
        }
        if (!(rmax > 0.0))
            rmax = 1.0;

        struct CameraPoint
        {
            const char *name;
            double dist;
            float pixel;
        };
        const CameraPoint pts[] = {
            { "far",  rmax * 100.0, 1e6f },
            { "near", rmax * 0.05,  1.0f },
        };
        uint32_t tri_far = 0xFFFFFFFFu, tri_near = 0xFFFFFFFFu;

        for (uint32_t k = 0; k < 2; ++k)
        {
            const CameraPoint &p = pts[k];
            ClusterCameraParams cam{};
            cam.forward[2] = -1.0;
            cam.eye[0] = 0.0;
            cam.eye[1] = 0.0;
            cam.eye[2] = p.dist;
            cam.scale = 1.0;
            cam.proj11 = 1.0;
            cam.viewport_height = 1080.0;
            cam.near_plane = 0.01;
            cam.pixel_threshold = p.pixel;
            cam.ortho = false;

            hgl::ecs::ClusterCutProbeResult r{};
            const bool ok = probe_.RunCamera(clusters, work_item, cam, r);
            const double ratio = tri_leaf_all ? double(r.cpu_triangles) / double(tri_leaf_all) : 0.0;

            printf("[CUTPROBE] 6.23 cam=%-5s equal=%d cpu=%u gpu=%u tri=%u flips=%u gpu_flips=%u "
                   "margin=%.3e ratio=%d/1000\n",
                   p.name, r.equal ? 1 : 0, r.cpu_selected, r.gpu_selected, r.cpu_triangles,
                   r.closure_flips, r.gpu_closure_flips, r.decision_margin,
                   static_cast<int>(ratio * 1000.0));
            fflush(stdout);

            if (!ok || !r.equal || r.missing != 0 || r.extra != 0 || r.descriptor_mismatch != 0)
            {
                printf("[CUTPROBE] FAIL 6.23 cam=%s 对拍 missing=%u extra=%u desc=%u reason=%s\n",
                       p.name, r.missing, r.extra, r.descriptor_mismatch,
                       r.error ? r.error : "(no reason)");
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (!r.cpu_valid || r.hole_leaves != 0 || r.duplicate_leaves != 0 ||
                r.substitute_mismatches != 0)
            {
                printf("[CUTPROBE] FAIL 6.23 cam=%s 合法替代自证 valid=%d hole=%u dup=%u mism=%u\n",
                       p.name, r.cpu_valid ? 1 : 0, r.hole_leaves, r.duplicate_leaves,
                       r.substitute_mismatches);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (r.gpu_diag_illegal != 0 || r.gpu_closure_flips != r.closure_flips)
            {
                printf("[CUTPROBE] FAIL 6.23 cam=%s GPU 诊断 diag=%u flips=%u(cpu=%u)\n",
                       p.name, r.gpu_diag_illegal, r.gpu_closure_flips, r.closure_flips);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            // 相机档必须真的离阈值足够远，否则 GPU(float)/CPU(double) 的判定不可比（§4.2f）
            if (r.decision_margin < hgl::ecs::ClusterCutProbeResult::kMinDecisionMargin)
            {
                printf("[CUTPROBE] FAIL 6.23 cam=%s 判定余量不足 margin=%.3e group=%u\n",
                       p.name, r.decision_margin, r.margin_group);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (uint64_t(r.cpu_triangles) < tri_terminal || uint64_t(r.cpu_triangles) > tri_leaf_all)
            {
                printf("[CUTPROBE] FAIL 6.23 cam=%s tri=%u 不在独立重算的 [%llu, %llu] 内\n",
                       p.name, r.cpu_triangles,
                       static_cast<unsigned long long>(tri_terminal),
                       static_cast<unsigned long long>(tri_leaf_all));
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            if (k == 0)
                tri_far = r.cpu_triangles;
            else
                tri_near = r.cpu_triangles;
        }

        // §6.23 的两条相机结论：far.tri <= near.tri，且远观（像素预算 1e6）落到最粗 legal cut
        if (tri_far > tri_near)
        {
            printf("[CUTPROBE] FAIL 6.23 cam: far.tri=%u > near.tri=%u（像素换算方向可疑）\n",
                   tri_far, tri_near);
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        if (tri_far != tri_terminal)
        {
            printf("[CUTPROBE] FAIL 6.23 cam: far.tri=%u != tri_lowest=%llu（远观未落到最粗）\n",
                   tri_far, static_cast<unsigned long long>(tri_terminal));
            fflush(stdout);
            probe_failed_ = true;
            return;
        }

        printf("[CUTPROBE] 6.23 cam: rmax=%.4f far=%u(==tri_lowest) near=%u(tri_leaf=%llu)，两点合法且 far<=near\n",
               rmax, tri_far, tri_near, static_cast<unsigned long long>(tri_leaf_all));
        fflush(stdout);
    }

    // ── W5（contract §4.2g）：WorkItem 生成核 + 逐实例 LocalToWorld ────────────────
    // 一份资产摆 4 个实例（geometry_id 唯一、池区间不重复；资产没有被复制第二份）：
    // 视距、缩放、朝向、正交位各不相同。L2W 表在非零基行之前放 3 行「大尺度诱饵」，
    // 核里漏加 l2w_base_row 就会读到诱饵行 ⇒ 与 CPU 参考当场分叉。
    // 链路：gen GPU 核 → 整段回读 → 与 CPU BuildReference 逐字段对拍（含未用行哨兵）
    //       → 生成项直接喂 RunCameraBatch（逐项矩阵）→ GPU 三核与 CPU oracle 逐 ID 对拍，
    //         并自证「同资产不同实例 ⇒ 命中不同」与「换实例矩阵 ⇒ 结果跟着换」。
    void RunWorkItemGenCase(const ClusterGeometryData &clusters)
    {
        auto *pool = GetGraphicsContext() ? GetGraphicsContext()->GetGlobalSSBOBufferRegistry() : nullptr;
        if (!pool || !gen_.IsReady())
        {
            printf("[CUTPROBE] FAIL gen: 生成核未就绪（pool=%p gen_ready=%d）\n",
                   (const void *)pool, gen_.IsReady() ? 1 : 0);
            fflush(stdout);
            probe_failed_ = true;
            return;
        }

        typedef hgl::scene::ssbo::ClusterGeometryBaseRow BaseRow;
        const uint32_t gid = geometry_->GetGeometryID();
        const uint64_t addr_base = pool->GetGPUBase(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool);
        const uint32_t cap_base = pool->GetCapacity(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool);
        const BaseRow *brow = pool->GetTypedRow<BaseRow>(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool, gid);
        const BaseRow *base_rows = pool->GetTypedRow<BaseRow>(::hgl::scene::GlobalSSBOType::ClusterGeometryBasePool, 0);
        if (addr_base == 0 || cap_base == 0 || brow == nullptr || base_rows == nullptr)
        {
            printf("[CUTPROBE] FAIL gen: 基址表未就绪（addr=%llu cap=%u row=%d mirror=%d gid=%u）\n",
                   (unsigned long long)addr_base, cap_base, brow ? 1 : 0, base_rows ? 1 : 0, gid);
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        if ((brow->flags & hgl::scene::ssbo::kClusterGeometryBaseFlagHasDag) == 0 ||
            brow->cluster_count == 0 || brow->group_count == 0)
        {
            printf("[CUTPROBE] FAIL gen: 基行没标 HasDag（flags=%u cluster=%u group=%u）\n",
                   brow->flags, brow->cluster_count, brow->group_count);
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        // 基行必须与 BuildClusterWorkItem 用的偏移同源，否则「核给出的绝对基址」无从校验
        if (brow->cluster_first != geometry_->GetClusterMetaOffset() ||
            brow->group_first != geometry_->GetClusterGroupOffset() ||
            brow->descriptor_first != geometry_->GetClusterDescriptorOffset() ||
            brow->cluster_count != geometry_->GetClusterCount() ||
            brow->group_count != geometry_->GetClusterGroupCount())
        {
            printf("[CUTPROBE] FAIL gen: 基行与几何偏移不一致 base=%u+%u/%u+%u/%u "
                   "geo=%u+%u/%u+%u/%u\n",
                   brow->cluster_first, brow->cluster_count, brow->group_first, brow->group_count,
                   brow->descriptor_first,
                   geometry_->GetClusterMetaOffset(), geometry_->GetClusterCount(),
                   geometry_->GetClusterGroupOffset(), geometry_->GetClusterGroupCount(),
                   geometry_->GetClusterDescriptorOffset());
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        printf("[CUTPROBE] gen: base gid=%u addr=%llu cap=%u cluster=%u+%u group=%u+%u desc=%u\n",
               gid, (unsigned long long)addr_base, cap_base,
               brow->cluster_first, brow->cluster_count, brow->group_first, brow->group_count,
               brow->descriptor_first);
        fflush(stdout);

        constexpr uint32_t kBaseRow = 3;      // 非零基行：漏加基址立刻读到诱饵行
        constexpr uint32_t kInstances = 4;
        constexpr uint32_t kRows = kBaseRow + kInstances;
        // 深度/缩放刻意让「缩放 ÷ 视距」逐项互不相同：4 项的相对误差比 ≈ 1 : 0.33 : 1.5 : 0.75
        static const double kDepth[] = { 8.0, 12.0, 16.0, 24.0 };
        static const double kScale[] = { 1.0, 0.5, 3.0, 1.5 };
        static const double kYaw[] = { 0.0, 0.7, -1.3, 2.6 };
        static const double kPitch[] = { 0.0, 0.6, -0.9, 1.7 };
        static const bool kOrtho[] = { false, false, true, false };

        double bound = 1.0;
        for (int g = 0; g < clusters.groups.GetCount(); ++g)
        {
            const hgl::scene::ssbo::ClusterGroupRow &row = clusters.groups[g];
            double cx = double(row.center_radius.x); if (cx < 0.0) cx = -cx;
            double cy = double(row.center_radius.y); if (cy < 0.0) cy = -cy;
            double cz = double(row.center_radius.z); if (cz < 0.0) cz = -cz;
            double r = double(row.center_radius.w); if (r < 0.0) r = -r;
            const double ext = cx + cy + cz + r;
            if (ext > bound)
                bound = ext;
        }

        const double cam_dist = bound * 32.0;
        hgl::ValueArray<float> l2w;
        l2w.Resize(int(kRows) * 16);
        for (uint32_t r = 0; r < kBaseRow; ++r)
            MakeL2WRow(l2w.GetData() + int(r) * 16, 0.0, 0.0, 0.0, 0.0, 0.0, 1024.0);
        for (uint32_t i = 0; i < kInstances; ++i)
        {
            MakeL2WRow(l2w.GetData() + int(kBaseRow + i) * 16,
                       bound * 0.2 * double(i), 0.0, cam_dist - bound * kDepth[i],
                       kYaw[i], kPitch[i], kScale[i]);
        }

        ClusterCameraParams cam{};
        cam.forward[2] = -1.0;
        cam.eye[0] = 0.0;
        cam.eye[1] = 0.0;
        cam.eye[2] = cam_dist;
        cam.scale = 1.0;
        cam.proj11 = 1.0;
        cam.viewport_height = 1080.0;
        cam.near_plane = 0.01;
        cam.ortho = false;
        cam.pixel_threshold = 1.0f;        // 占位：统计像素误差不用阈值

        hgl::ValueArray<double> px;
        AnsiString perr;
        if (!CollectClusterCameraPixelErrors(clusters, cam, px, perr))
        {
            printf("[CUTPROBE] FAIL gen: 像素误差统计：%s\n", perr.c_str());
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        cam.pixel_threshold = PickCameraThreshold(px, kRegimeMid);
        const float initial_threshold = cam.pixel_threshold;
        bool comparable = false;
        for (int step = 0; step < 101 && !comparable; ++step)
        {
            const int offset = (step + 1) / 2 * ((step & 1) ? 1 : -1);
            cam.pixel_threshold = initial_threshold * float(1.0 + 0.01 * offset);
            comparable = true;
            for (uint32_t i = 0; i < kInstances; ++i)
            {
                ClusterCameraParams instance_cam = cam;
                double instance_matrix[16];
                for (int j = 0; j < 16; ++j)
                    instance_matrix[j] = double(l2w[int(kBaseRow + i) * 16 + j]);
                instance_cam.l2w = instance_matrix;
                instance_cam.ortho = kOrtho[i];
                if (ClusterCameraDecisionMargin(clusters, instance_cam)
                    < hgl::ecs::ClusterCutProbeResult::kMinDecisionMargin)
                {
                    comparable = false;
                    break;
                }
            }
        }
        if (!comparable)
        {
            GLogError(u8"[CUTPROBE] 无法找到逐实例可比的阈值");
            probe_failed_ = true;
            return;
        }
        uint32_t encoded_px = 0;
        if (!EncodeProbePx(cam, encoded_px))
        {
            probe_failed_ = true;
            return;
        }

        // ── 候选：只有身份，没有基址（自带基址正是核要拒的形态）──
        hgl::ValueArray<hgl::scene::ssbo::ClusterWorkItem> cands;
        for (uint32_t i = 0; i < kInstances; ++i)
        {
            hgl::scene::ssbo::ClusterWorkItem c{};
            c.instance_row = i;                    // 相对 L2W 基行的行号
            c.part_row = 40 + i;                   // 与 W3/W4 用例的 (1,0)/(1,1) 不撞
            c.geometry_id = gid;
            c.entity_index = 7000 + i;
            c.view_error_scale = encoded_px;       // 生成核原样保留（逐项阈值随身份走）
            c.flags = kOrtho[i] ? hgl::scene::ssbo::kClusterWorkItemFlagOrtho : 0u;
            cands.Add(c);
        }

        hgl::ecs::ClusterWorkItemGenInput gin{};
        gin.candidates = cands.GetData();
        gin.candidate_count = kInstances;
        gin.capacity = kInstances + 2;             // 多出 2 行：必须仍是 0xDEADBEEF 哨兵
        gin.addr_geometry_base = addr_base;
        gin.geometry_base_capacity = cap_base;

        // 发射顺序由 atomicAdd 抢占决定（同一 dispatch 内跨 invocation 无序），
        // 因此只能按身份 (instance_row, part_row) 配对比较，禁止按行号对拍。
        // 返回值：-1 = 没有该身份；-2 = 同一身份出现多次（发射重复）。
        auto find_row = [](const hgl::ValueArray<hgl::scene::ssbo::ClusterWorkItem> &rows,
                           uint32_t n, uint32_t instance_row, uint32_t part_row) -> int
        {
            int found = -1;
            for (uint32_t i = 0; i < n; ++i)
            {
                if (rows[int(i)].instance_row == instance_row &&
                    rows[int(i)].part_row == part_row)
                {
                    if (found >= 0)
                        return -2;
                    found = int(i);
                }
            }
            return found;
        };

        auto gen_once = [&](const hgl::ecs::ClusterWorkItemGenInput &in,
                            const char *tag) -> bool
        {
            hgl::ecs::ClusterWorkItemGenResult ref{};
            if (!hgl::ecs::ClusterWorkItemGen::BuildReference(in, base_rows, ref))
            {
                printf("[CUTPROBE] FAIL gen-%s: CPU 参考生成失败\n", tag);
                fflush(stdout);
                return false;
            }
            hgl::ecs::ClusterWorkItemGenResult gpu{};
            if (!gen_.Run(in, gpu))
            {
                printf("[CUTPROBE] FAIL gen-%s: GPU 生成失败（%s）\n",
                       tag, gpu.error ? gpu.error : "(no reason)");
                fflush(stdout);
                return false;
            }

            const uint32_t written = (gpu.count < in.capacity) ? gpu.count : in.capacity;
            const uint32_t written_ref = (ref.count < in.capacity) ? ref.count : in.capacity;
            int mismatch = 0, dirty = 0;
            if (gpu.count != ref.count || gpu.overflow != ref.overflow ||
                gpu.rejected != ref.rejected || written != written_ref)
                ++mismatch;
            for (uint32_t i = 0; i < written_ref; ++i)
            {
                // 每个参考行都必须在 GPU 侧唯一出现且逐字节相同（行序无关）
                const hgl::scene::ssbo::ClusterWorkItem &r = ref.emitted[int(i)];
                const int g = find_row(gpu.emitted, written, r.instance_row, r.part_row);
                if (g < 0 ||
                    std::memcmp(&gpu.emitted[g], &r,
                                sizeof(hgl::scene::ssbo::ClusterWorkItem)) != 0)
                {
                    ++mismatch;
                }
            }
            for (uint32_t i = written; i < in.capacity; ++i)
            {
                const uint32_t *w = reinterpret_cast<const uint32_t *>(&gpu.emitted[int(i)]);
                for (int k = 0; k < 12; ++k)
                {
                    if (w[k] != 0xDEADBEEFu)
                    {
                        ++dirty;
                        break;
                    }
                }
            }
            printf("[CUTPROBE] gen-%-6s cap=%u count=%u/%u overflow=%u/%u rejected=%u/%u "
                   "mismatch=%d dirty_tail=%d\n",
                   tag, in.capacity, gpu.count, ref.count, gpu.overflow, ref.overflow,
                   gpu.rejected, ref.rejected, mismatch, dirty);
            fflush(stdout);

            if (mismatch != 0 || dirty != 0 || gpu.capacity != in.capacity ||
                gpu.overflowed != ref.overflowed)
                return false;
            // 发射结果按候选顺序规范化后带出，供后续逐项 cut 使用（只有 clean 一次会带出）
            if (std::strcmp(tag, "clean") == 0)
            {
                gen_rows_.Clear();
                for (uint32_t i = 0; i < in.candidate_count; ++i)
                {
                    const int g = find_row(gpu.emitted, written,
                                           cands[int(i)].instance_row, cands[int(i)].part_row);
                    if (g >= 0)
                        gen_rows_.Add(gpu.emitted[g]);
                }
                if (uint32_t(gen_rows_.GetCount()) != written)
                    return false;               // 身份配对后行数不符 ⇒ 漏行或重复
            }
            return true;
        };

        if (!gen_once(gin, "clean"))
        {
            probe_failed_ = true;
            return;
        }
        if (gen_rows_.GetCount() != int(kInstances))
        {
            printf("[CUTPROBE] FAIL gen: 发射行数 %d != 候选数 %u\n",
                   gen_rows_.GetCount(), kInstances);
            fflush(stdout);
            probe_failed_ = true;
            return;
        }
        // 生成行必须已带绝对基址（= 基行给出的池偏移），且正交位逐项保留
        for (uint32_t i = 0; i < kInstances; ++i)
        {
            const hgl::scene::ssbo::ClusterWorkItem &e = gen_rows_[int(i)];
            const bool want_ortho = (cands[int(i)].flags & hgl::scene::ssbo::kClusterWorkItemFlagOrtho) != 0u;
            const bool got_ortho = (e.flags & hgl::scene::ssbo::kClusterWorkItemFlagOrtho) != 0u;
            if (e.cluster_first != brow->cluster_first || e.cluster_count != brow->cluster_count ||
                e.group_first != brow->group_first || e.group_count != brow->group_count ||
                e.descriptor_first != brow->descriptor_first || e.geometry_id != gid ||
                e.instance_row != i || e.view_error_scale != encoded_px ||
                (e.flags & hgl::scene::ssbo::kClusterWorkItemFlagHasLod) == 0 || got_ortho != want_ortho)
            {
                printf("[CUTPROBE] FAIL gen: 第 %u 行字段不符（first=%u/%u/%u flags=%u px=%u）\n",
                       i, e.cluster_first, e.group_first, e.descriptor_first, e.flags,
                       e.view_error_scale);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
        }

        // ── 非法候选插在合法行中间：rejected 计数正确，且合法行内容不受影响 ──
        {
            hgl::ValueArray<hgl::scene::ssbo::ClusterWorkItem> mixed;
            mixed.Add(cands[0]);
            hgl::scene::ssbo::ClusterWorkItem selfbase = cands[1];
            selfbase.cluster_first = 7;                    // 自带基址 ⇒ 非法
            mixed.Add(selfbase);
            mixed.Add(cands[1]);
            hgl::scene::ssbo::ClusterWorkItem oob = cands[2];
            oob.geometry_id = cap_base;                    // 越界 ⇒ 非法
            mixed.Add(oob);
            mixed.Add(cands[2]);
            mixed.Add(cands[3]);

            hgl::ecs::ClusterWorkItemGenInput min_ = gin;
            min_.candidates = mixed.GetData();
            min_.candidate_count = 6;
            min_.capacity = 8;
            if (!gen_once(min_, "reject"))
            {
                probe_failed_ = true;
                return;
            }
            hgl::ecs::ClusterWorkItemGenResult mref{};
            hgl::ecs::ClusterWorkItemGenResult mgpu{};
            if (!hgl::ecs::ClusterWorkItemGen::BuildReference(min_, base_rows, mref) ||
                !gen_.Run(min_, mgpu))
            {
                probe_failed_ = true;
                return;
            }
            if (mgpu.count != kInstances || mgpu.rejected != 2 || mgpu.overflow != 0)
            {
                printf("[CUTPROBE] FAIL gen-reject: count=%u rejected=%u overflow=%u（期望 4/2/0）\n",
                       mgpu.count, mgpu.rejected, mgpu.overflow);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
            // 非法候选不得影响合法行：每个身份在两次跑里都必须逐字节同内容（行序无关）
            const uint32_t mwritten = (mgpu.count < min_.capacity) ? mgpu.count : min_.capacity;
            for (int i = 0; i < gen_rows_.GetCount(); ++i)
            {
                const hgl::scene::ssbo::ClusterWorkItem &r = gen_rows_[i];
                const int g = find_row(mgpu.emitted, mwritten, r.instance_row, r.part_row);
                if (g < 0 ||
                    std::memcmp(&mgpu.emitted[g], &r,
                                sizeof(hgl::scene::ssbo::ClusterWorkItem)) != 0)
                {
                    printf("[CUTPROBE] FAIL gen-reject: 身份 %u/%u 的行被非法候选影响\n",
                           r.instance_row, r.part_row);
                    fflush(stdout);
                    probe_failed_ = true;
                    return;
                }
            }
        }

        // ── 溢出注入：容量小于合法候选数 ⇒ count 仍按占位计，只写前 capacity 行 ──
        {
            hgl::ecs::ClusterWorkItemGenInput ovf = gin;
            ovf.capacity = 2;
            if (!gen_once(ovf, "ovf"))
            {
                probe_failed_ = true;
                return;
            }
            hgl::ecs::ClusterWorkItemGenResult oref{};
            hgl::ecs::ClusterWorkItemGenResult ogpu{};
            if (!hgl::ecs::ClusterWorkItemGen::BuildReference(ovf, base_rows, oref) ||
                !gen_.Run(ovf, ogpu))
            {
                probe_failed_ = true;
                return;
            }
            if (ogpu.count != kInstances || ogpu.overflow != kInstances - 2 ||
                ogpu.rejected != 0 || !ogpu.overflowed)
            {
                printf("[CUTPROBE] FAIL gen-ovf: count=%u overflow=%u rejected=%u（期望 4/2/0）\n",
                       ogpu.count, ogpu.overflow, ogpu.rejected);
                fflush(stdout);
                probe_failed_ = true;
                return;
            }
        }

        // ── 逐项 LocalToWorld 的相机批次：矩阵来自探针上传的表 ──
        hgl::ecs::ClusterCutProbePool pp = probe_pool_;
        pp.l2w = l2w.GetData();
        pp.l2w_rows = kRows;
        pp.l2w_base_row = kBaseRow;
        probe_.SetPoolSource(pp);

        auto run_instances = [&](const uint32_t *inst_map, uint32_t *counts, const char *tag) -> bool
        {
            hgl::ValueArray<hgl::ecs::ClusterCutProbeItem> items;
            for (uint32_t i = 0; i < kInstances; ++i)
            {
                hgl::ecs::ClusterCutProbeItem it{};
                it.clusters = &clusters;
                it.work_item = gen_rows_[int(i)];
                if (inst_map)
                    it.work_item.instance_row = inst_map[int(i)];
                items.Add(it);
            }

            hgl::ecs::ClusterCutProbeBatch b{};
            const bool ok = probe_.RunCameraBatch(items, cam, b);
            for (uint32_t i = 0; i < kInstances; ++i)
                counts[i] = (int(i) < b.items.GetCount()) ? b.items[int(i)].gpu_selected : 0u;

            double min_margin = 1.0;
            for (int i = 0; i < b.items.GetCount(); ++i)
            {
                const double m = b.items[i].decision_margin;
                if (m >= 0.0 && m < min_margin)
                    min_margin = m;
            }
            printf("[CUTPROBE] l2w-%-6s ok=%d equal=%d total=%u n0=%u n1=%u n2=%u n3=%u "
                   "foreign=%u dup=%u diag=%u ovf=%u margin=%.3e\n",
                   tag, ok ? 1 : 0, b.equal ? 1 : 0, b.gpu_total,
                   counts[0], counts[1], counts[2], counts[3],
                   b.foreign_rows, b.duplicate_rows, b.diag_illegal, b.gpu_overflow, min_margin);
            fflush(stdout);

            if (!ok || !b.equal || b.items.GetCount() != int(kInstances) ||
                b.gpu_total != b.partition_sum || b.foreign_rows != 0 ||
                b.duplicate_rows != 0 || b.diag_illegal != 0 || b.gpu_overflow != 0)
                return false;
            for (int i = 0; i < b.items.GetCount(); ++i)
            {
                if (!b.items[i].equal || !b.items[i].cpu_valid ||
                    b.items[i].missing || b.items[i].extra || b.items[i].descriptor_mismatch ||
                    b.items[i].decision_margin < hgl::ecs::ClusterCutProbeResult::kMinDecisionMargin)
                    return false;
            }
            return true;
        };

        uint32_t per_a[kInstances] = { 0u, 0u, 0u, 0u };
        uint32_t per_b[kInstances] = { 0u, 0u, 0u, 0u };
        if (!run_instances(nullptr, per_a, "inst"))
        {
            printf("[CUTPROBE] FAIL l2w: 逐项矩阵批次未通过\n");
            fflush(stdout);
            probe_.SetPoolSource(probe_pool_);
            probe_failed_ = true;
            return;
        }

        // 同资产、同池基址、同相机 ⇒ 命中差异只能来自逐实例矩阵
        int distinct = 0;
        for (uint32_t i = 0; i < kInstances; ++i)
        {
            bool seen = false;
            for (uint32_t j = 0; j < i; ++j)
            {
                if (per_a[j] == per_a[i])
                    seen = true;
            }
            if (!seen)
                ++distinct;
        }
        printf("[CUTPROBE] l2w: 实例命中 distinct=%d n0=%u n1=%u n2=%u n3=%u（基行=%u 表行=%u）\n",
               distinct, per_a[0], per_a[1], per_a[2], per_a[3], kBaseRow, kRows);
        fflush(stdout);
        if (distinct < 2 || per_a[0] == per_a[1])
        {
            printf("[CUTPROBE] FAIL l2w: 逐实例矩阵没有改变命中（distinct=%d）\n", distinct);
            fflush(stdout);
            probe_.SetPoolSource(probe_pool_);
            probe_failed_ = true;
            return;
        }

        // 交换 0/1 两个实例的矩阵行：结果必须跟着交换（两侧都没把矩阵当摆设）
        static const uint32_t kSwap[kInstances] = { 1u, 0u, 2u, 3u };
        if (!run_instances(kSwap, per_b, "swap"))
        {
            printf("[CUTPROBE] FAIL l2w-swap: 换矩阵行的批次未通过\n");
            fflush(stdout);
            probe_.SetPoolSource(probe_pool_);
            probe_failed_ = true;
            return;
        }
        if (per_b[0] != per_a[1] || per_b[1] != per_a[0] ||
            per_b[2] != per_a[2] || per_b[3] != per_a[3])
        {
            printf("[CUTPROBE] FAIL l2w-swap: 换行后命中未跟着换（%u,%u -> %u,%u）\n",
                   per_a[0], per_a[1], per_b[0], per_b[1]);
            fflush(stdout);
            probe_.SetPoolSource(probe_pool_);
            probe_failed_ = true;
            return;
        }

        // ── W6（contract §4.2h）：GPU 生成链 —— 生成核与 NF/闭包/cut 在**同一次提交**里 ──
        // 与上面 l2w 批次的唯一差别：work item 表不再由宿主上传，cut 读的是生成核发射的行，
        // 活行由计数表门控（`addr_wi_count`），派发 y 维按容量而非项数。
        pp.base_rows = base_rows;
        pp.base_rows_count = cap_base;
        pp.addr_geometry_base = addr_base;
        probe_.SetPoolSource(pp);

        hgl::ValueArray<hgl::ecs::ClusterCutProbeItem> chain_items;
        for (uint32_t i = 0; i < kInstances; ++i)
        {
            hgl::ecs::ClusterCutProbeItem it{};
            it.clusters = &clusters;
            it.work_item = gen_rows_[int(i)];
            chain_items.Add(it);
        }

        for (int chain = 0; chain < 2; ++chain)
        {
            auto *device = GetGraphicsContext()->GetDevice();
            hgl::AutoDelete<hgl::render::vulkan::Queue> blocker(device->CreateQueue("ClusterCutProbe.CutTimeout", 1));
            hgl::AutoDelete<Semaphore> gate(device->CreateTimelineSemaphore("ClusterCutProbe.CutTimeoutGate"));
            const VkCommandBuffer cmd = device->CreateCommandBuffer("ClusterCutProbe.CutTimeout.Cmd");
            VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
            begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            if (!blocker || !gate || cmd == VK_NULL_HANDLE ||
                vkBeginCommandBuffer(cmd, &begin) != VK_SUCCESS ||
                vkEndCommandBuffer(cmd) != VK_SUCCESS)
            {
                probe_failed_ = true;
                return;
            }
            const SemaphoreSubmit wait = SemaphoreSubmit::Wait(gate, 1, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
            if (!blocker->Submit(&cmd, 1, &wait, 1, nullptr, 0))
            {
                probe_failed_ = true;
                return;
            }

            hgl::ecs::ClusterCutProbeBatch timed{};
            const bool rejected = chain
                ? !probe_.RunGpuGenChain(gen_, 0, chain_items, cam, kInstances, timed)
                : !probe_.RunCameraBatch(chain_items, cam, timed);
            const bool guarded = rejected && probe_.HasPending() &&
                !probe_.WaitPending(chain ? &gen_ : nullptr, 0) &&
                !probe_.RunGpuGenChain(gen_, 1, chain_items, cam, kInstances, timed);
            probe_.Shutdown();
            const bool retained = probe_.IsReady() && !probe_.Init(GetGraphicsContext());

            VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO};
            signal.semaphore = static_cast<VkSemaphore>(*gate);
            signal.value = 1;
            if (vkSignalSemaphore(device->GetDevice(), &signal) != VK_SUCCESS ||
                !blocker->WaitLastSubmitFence())
            {
                GLogError(u8"[CUTPROBE] cut timeout: blocker completion unproven");
                blocker.Discard();
                gate.Discard();
                probe_failed_ = true;
                return;
            }
            hgl::ecs::ClusterWorkItemGen wrong_gen;
            const bool wrong_rejected = !chain || !probe_.WaitPending(&wrong_gen, 5ull * HGL_NANO_SEC_PER_SEC);
            const bool recovered = probe_.WaitPending(chain ? &gen_ : nullptr, 5ull * HGL_NANO_SEC_PER_SEC);
            if (!guarded || !retained || !wrong_rejected || !recovered || probe_.HasPending())
            {
                GLogError(u8"[CUTPROBE] cut timeout: recovery failed chain=%d", chain);
                probe_failed_ = true;
                return;
            }
            GLogInfo(u8"[CUTPROBE] cut timeout: private resources recovered chain=%d", chain);
        }

        uint32_t per_c[kInstances] = { 0u, 0u, 0u, 0u };
        auto run_chain = [&](const uint32_t cap, const char *tag,
                             hgl::ecs::ClusterCutProbeBatch &b) -> bool
        {
            const bool ok = probe_.RunGpuGenChain(gen_, 0, chain_items, cam, cap, b);
            for (uint32_t i = 0; i < kInstances; ++i)
                per_c[i] = (int(i) < b.items.GetCount()) ? b.items[int(i)].gpu_selected : 0u;
            printf("[CUTPROBE] chain-%-5s ok=%d equal=%d total=%u n0=%u n1=%u n2=%u n3=%u "
                   "gen=%u/%u/%u/%u foreign=%u dup=%u diag=%u err=%s\n",
                   tag, ok ? 1 : 0, b.equal ? 1 : 0, b.gpu_total,
                   per_c[0], per_c[1], per_c[2], per_c[3],
                   b.gen_count, b.gen_overflow, b.gen_rejected, b.gen_capacity,
                   b.foreign_rows, b.duplicate_rows, b.diag_illegal,
                   b.error ? b.error : "-");
            fflush(stdout);
            return ok;
        };

        // (1) 容量恰好 = 项数：链式结果必须与宿主喂表逐 ID 相同（per_c == per_a）
        hgl::ecs::ClusterCutProbeBatch bc{};
        if (!run_chain(kInstances, "exact", bc) || !bc.equal ||
            bc.gen_count != kInstances || bc.gen_overflow != 0 || bc.gen_rejected != 0 ||
            bc.gen_capacity != kInstances || bc.gpu_total != bc.partition_sum ||
            bc.foreign_rows != 0 || bc.duplicate_rows != 0 || bc.diag_illegal != 0 ||
            bc.gpu_overflow != 0)
        {
            printf("[CUTPROBE] FAIL chain: 精确容量链未通过\n");
            fflush(stdout);
            probe_.SetPoolSource(probe_pool_);
            probe_failed_ = true;
            return;
        }
        for (uint32_t i = 0; i < kInstances; ++i)
        {
            if (per_c[i] != per_a[i])
            {
                printf("[CUTPROBE] FAIL chain: 第 %u 项命中 %u != 宿主喂表 %u\n",
                       i, per_c[i], per_a[i]);
                fflush(stdout);
                probe_.SetPoolSource(probe_pool_);
                probe_failed_ = true;
                return;
            }
        }

        // (2) 容量 > 活行：多出来的行是 0xDEADBEEF 哨兵，必须被计数门控跳过。
        //     没有门控时 cut 会拿哨兵里的 0xDEADBEEF 当基址越界读，结果必然分叉。
        if (!run_chain(kInstances + 2, "spare", bc) || !bc.equal ||
            bc.gen_count != kInstances || bc.gen_capacity != kInstances + 2 ||
            bc.gpu_total != bc.partition_sum || bc.foreign_rows != 0 ||
            bc.duplicate_rows != 0 || bc.diag_illegal != 0)
        {
            printf("[CUTPROBE] FAIL chain: 富余容量链未通过（哨兵行未被门控跳过）\n");
            fflush(stdout);
            probe_.SetPoolSource(probe_pool_);
            probe_failed_ = true;
            return;
        }
        for (uint32_t i = 0; i < kInstances; ++i)
        {
            if (per_c[i] != per_a[i])
            {
                printf("[CUTPROBE] FAIL chain: 富余容量下第 %u 项命中 %u != %u\n",
                       i, per_c[i], per_a[i]);
                fflush(stdout);
                probe_.SetPoolSource(probe_pool_);
                probe_failed_ = true;
                return;
            }
        }

        // (3) 容量 < 合法候选数：只能事后发现 ⇒ 整批作废。截断后的集合「看着自洽」
        //     （无外来行、无重复、可完整划分）正是必须作废的理由 —— 不作废就是静默错。
        if (run_chain(kInstances - 1, "ovf", bc) || bc.equal || !bc.error ||
            bc.gen_overflow != 1 || bc.gen_count != kInstances ||
            bc.gen_capacity != kInstances - 1 || bc.foreign_rows != 0 ||
            bc.duplicate_rows != 0 || bc.gpu_total != bc.partition_sum)
        {
            printf("[CUTPROBE] FAIL chain-ovf: 溢出未按整批作废口径处理"
                   "（count=%u overflow=%u capacity=%u foreign=%u dup=%u）\n",
                   bc.gen_count, bc.gen_overflow, bc.gen_capacity,
                   bc.foreign_rows, bc.duplicate_rows);
            fflush(stdout);
            probe_.SetPoolSource(probe_pool_);
            probe_failed_ = true;
            return;
        }

        // (4) 负例必须在**提交前**拒掉：槽号越界、容量越界都不许摸 GPU
        {
            hgl::ecs::ClusterCutProbeBatch nb{};
            const char *e1 = nullptr, *e2 = nullptr;
            if (probe_.RunGpuGenChain(gen_, hgl::ecs::ClusterWorkItemGen::kStreamSlots,
                                      chain_items, cam, kInstances, nb) || nb.ran)
            {
                printf("[CUTPROBE] FAIL chain-neg: 越界帧槽未被提交前拒绝\n");
                fflush(stdout);
                probe_.SetPoolSource(probe_pool_);
                probe_failed_ = true;
                return;
            }
            e1 = nb.error;
            if (probe_.RunGpuGenChain(gen_, 0, chain_items, cam,
                                      hgl::ecs::ClusterWorkItemGen::kMaxCandidates + 1u, nb) || nb.ran)
            {
                printf("[CUTPROBE] FAIL chain-neg: 越界容量未被提交前拒绝\n");
                fflush(stdout);
                probe_.SetPoolSource(probe_pool_);
                probe_failed_ = true;
                return;
            }
            e2 = nb.error;
            printf("[CUTPROBE] chain-neg: 越界帧槽/容量提交前拒绝 ok（%s / %s）\n",
                   e1 ? e1 : "-", e2 ? e2 : "-");
            fflush(stdout);
        }

        // (5) 帧槽隔离：两个槽各自持有可写区，后一次跑不得覆写前一槽在飞的发射表
        {
            hgl::ecs::ClusterWorkItemGenResult ra{}, rb{}, ra2{};
            hgl::ValueArray<hgl::scene::ssbo::ClusterWorkItem> cand_a;
            for (uint32_t i = 0; i < kInstances; ++i)
            {
                hgl::scene::ssbo::ClusterWorkItem c = chain_items[int(i)].work_item;
                c.cluster_first = c.group_first = c.descriptor_first = 0u;
                cand_a.Add(c);
            }
            hgl::ecs::ClusterWorkItemGenInput in_a{};
            in_a.candidates = cand_a.GetData();
            in_a.candidate_count = kInstances;
            in_a.capacity = kInstances;
            in_a.addr_geometry_base = addr_base;
            in_a.geometry_base_capacity = cap_base;

            hgl::ValueArray<hgl::scene::ssbo::ClusterWorkItem> cand_b;
            for (uint32_t i = 0; i < kInstances; ++i)
            {
                hgl::scene::ssbo::ClusterWorkItem c = cand_a[int(i)];
                c.part_row += 100;                     // 换身份：B 槽的表与 A 槽必须可分辨
                cand_b.Add(c);
            }
            hgl::ecs::ClusterWorkItemGenInput in_b = in_a;
            in_b.candidates = cand_b.GetData();
            in_b.capacity = kInstances + 1;

            const uint32_t slot_a = 5, slot_b = 6;
            if (!RunStreamTimeoutRecoveryCase(in_a) || !RunStreamLifecycleCase(in_a, in_b) ||
                !gen_.StreamRun(slot_a, in_a, ra) || !gen_.StreamRun(slot_b, in_b, rb) ||
                !gen_.StreamReadback(slot_a, ra2))
            {
                printf("[CUTPROBE] FAIL slot: 帧槽流跑不通\n");
                fflush(stdout);
                probe_.SetPoolSource(probe_pool_);
                probe_failed_ = true;
                return;
            }
            int dirty = 0;
            for (uint32_t i = 0; i < ra2.count && i < kInstances; ++i)
            {
                const uint32_t want = cand_a[int(i)].part_row;
                const int g = find_row(ra2.emitted, ra2.count, cand_a[int(i)].instance_row, want);
                if (g < 0 || ra2.emitted[g].part_row != want)
                    ++dirty;
                if (std::memcmp(&ra.emitted[int(i)], &ra2.emitted[int(i)],
                                sizeof(hgl::scene::ssbo::ClusterWorkItem)) != 0)
                    ++dirty;         // 后一次 B 槽跑写花了 A 槽
            }
            for (uint32_t i = 0; i < rb.count && i < kInstances; ++i)
            {
                if (find_row(ra2.emitted, ra2.count, rb.emitted[int(i)].instance_row,
                             rb.emitted[int(i)].part_row) >= 0)
                    ++dirty;         // B 槽的行出现在 A 槽里 ⇒ 缓冲没按槽分开
            }
            printf("[CUTPROBE] slot: A(%u/%u cap=%u) B(%u cap=%u) 串槽=%d\n",
                   ra.count, ra2.count, ra.capacity, rb.count, rb.capacity, dirty);
            fflush(stdout);
            if (ra.count != kInstances || ra2.count != kInstances ||
                rb.count != kInstances || ra.capacity != kInstances ||
                rb.capacity != kInstances + 1 || dirty != 0)
            {
                printf("[CUTPROBE] FAIL slot: 帧槽可写区互相串写\n");
                fflush(stdout);
                probe_.SetPoolSource(probe_pool_);
                probe_failed_ = true;
                return;
            }
        }

        printf("[CUTPROBE] chain: 生成核+NF+闭包+cut 单次提交，精确/富余/溢出三档容量与帧槽隔离均达标\n");
        fflush(stdout);

        gen_.StreamRelease();
        probe_.SetPoolSource(probe_pool_);   // 退回标量口径，后续用例不受 L2W 影响
    }

    // ── 闭包补真反例搜索（contract §4.2f）────────────────────────────────
    // 真实资产的误差沿链单调，随手挑的阈值往往一次都不用补真；而 GPU 闭包核只有
    // 在 closure_flips > 0 时才真正被检验。这里在 CPU 侧网格扫描「视点距离 × 正交 ×
    // 像素误差分位」，挑补真次数最多且判定余量达标的一组相机，再交给 GPU 三核对拍。
    // 扫不到反例（该 DAG 的像素判据天然单调）时如实打印，不伪造用例。
    void RunClosureCaseSearch(const ClusterGeometryData &clusters,
                              ClusterGroupIndex &index,
                              const hgl::scene::ssbo::ClusterWorkItem &work_item,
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
                cam.forward[2] = -1.0;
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

        // W5：WorkItem 生成核（与探针独立的第二个管线）
        if (!gen_.Init(GetGraphicsContext()))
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

        // 定帧保护：到达帧上限仍未跑起来 ⇒ 显式判失败（统一退出协议）。
        if (example_perf_frames > 0 && GetCurrentFrame() >= example_perf_frames)
        {
            probe_done_ = true;
            probe_failed_ = true;
            g_probe_exit = 1;
            printf("[CUTPROBE] FAIL 探针未在定帧前完成（frames=%u pool_ready=%d retry=%d）\n",
                   GetCurrentFrame(), pool_ready_ ? 1 : 0, pool_retry_);
            fflush(stdout);
            hgl::app::RequestAppExit(1);
            return;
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
                    hgl::app::RequestAppExit(1);
                    return;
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

        // 判定失败时以非 0 返回码请求退出；PASS 路径由定帧退出，保留 done 行。
        if (probe_failed_)
            hgl::app::RequestAppExit(1);
    }
};

int os_main(int argc, os_char **argv)
{
    // rh5-cull-history（R4）：本 example 是帧槽流的验证工程（lifecycle 自测 +
    // 直调 StreamRun），进程级 opt-in 打开 ClusterWorkItemGen 的流生产门。
    hgl::ecs::ClusterWorkItemGen::SetStreamProductionEnabled(true);
    const int rc = RunFramework<ClusterCutProbeApp>(OS_TEXT("Cluster Cut Probe"), argc, argv, 1280, 720);
    return rc != 0 ? rc : g_probe_exit;
}
