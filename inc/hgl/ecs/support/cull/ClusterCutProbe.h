#pragma once

#include <hgl/graph/geo/ClusterReferenceCut.h>
#include <hgl/graph/geo/MeshletGeometryData.h>
#include <hgl/graph/ssbo/ClusterSelectionRows.h>
#include <hgl/graph/ssbo/ClusterWorkItem.h>
#include <hgl/type/ValueArray.h>

#include <cstdint>

namespace hgl::graph
{
    class GraphicsContext;
    class DeviceBuffer;
    class ComputePipeline;
}//namespace hgl::graph

/**
* 阶段 C3b-2：GPU compute cut 探针（**只做验证，不参与渲染**）。
* 见 doc/meshlet-lod-build-contract.md §4.2c / plan §0.12g。
*
* 做什么：把一份 `ClusterGeometryData` 的三张表 + 一个 WorkItem 上传到 GPU，跑
* `module/cluster/cluster_cut.comp`（与 CPU 侧 `BuildClusterReferenceCut` 同规则），
* 回读 Selected 集，再用 `CompareClusterCutSets` 与 CPU 参考 cut **逐 ID 对拍**。
*
* `RunCamera()`（C3-2，contract §4.2f）多跑两趟：`cluster_group_nf.comp` 逐组判定 +
* `cluster_closure.comp` 单调闭包，然后让 cut 核改读 NF 表；与 CPU 侧
* `BuildClusterCameraCut` 逐 ID 对拍，并核对 GPU 闭包次数与 CPU `closure_flips` 相等。
*
* 不做什么：不进世界状态、不写 GlobalSSBO 池、不改任何绘制路径 —— 缓冲是探针私有的，
* 用完即销毁，因此跑与不跑对画面零影响（这一点由示例的判据帧摘要守住）。
*/
namespace hgl::ecs
{
    struct ClusterCutProbeResult
    {
        bool ran = false;                 ///< 管线/dispatch/回读是否全部成功
        bool equal = false;               ///< GPU 集合与 CPU 参考 cut 逐 ID 相等
        const char *error = nullptr;      ///< 失败原因（静态串）

        uint32_t cpu_selected = 0;
        uint32_t gpu_selected = 0;        ///< header.selected_count（溢出时会 > 容量）
        uint32_t gpu_overflow = 0;        ///< header.overflow_flags
        uint32_t capacity = 0;

        uint32_t missing = 0;             ///< 参考集有、GPU 没有
        uint32_t extra = 0;               ///< GPU 多出来
        uint32_t descriptor_mismatch = 0; ///< ID 相同但 descriptor_row 不同

        uint32_t cpu_triangles = 0;       ///< 参考 cut 的三角形总数

        // C3-1（contract §4.2e）：CPU 参考 cut 的合法替代审计（诊断，不参与 GPU 对拍）
        bool cpu_valid = false;           ///< 无空洞 / 无重复 / 无替代失配
        uint32_t closure_flips = 0;       ///< 统一阈值下必须恒为 0（§6.12）
        uint64_t tri_leaf = 0;            ///< 覆盖上界（全叶）
        uint64_t tri_lowest = 0;          ///< 覆盖下界（terminal 组成员）
        uint32_t hole_leaves = 0;
        uint32_t duplicate_leaves = 0;
        uint32_t substitute_mismatches = 0;

        // C3-2（contract §4.2f）：相机模式专有；统一阈值模式下保持默认值
        bool camera_mode = false;
        uint32_t gpu_closure_flips = 0;   ///< diag[0]，必须 == closure_flips
        uint32_t gpu_diag_illegal = 0;    ///< diag[1] + diag[2]，必须为 0
        /// 最小判定余量 `|pixel-thr| / max(|pixel|,|thr|,1)`；< kMinDecisionMargin 时两侧结果不可比
        double decision_margin = 1.0;
        uint32_t margin_group = 0xFFFFFFFFu;

        /// GPU(float) 与 CPU(double) 判定可比性门槛（§4.2f：低于它不许当对拍用例）
        static constexpr double kMinDecisionMargin = 1.0e-4;
    };

    class ClusterCutProbe
    {
    public:
        ClusterCutProbe() = default;
        ~ClusterCutProbe();

        ClusterCutProbe(const ClusterCutProbe &) = delete;
        ClusterCutProbe &operator=(const ClusterCutProbe &) = delete;

        /// 建 compute 管线（从 ShaderLibrary 现编 `module/cluster/cluster_cut.comp`）。
        bool Init(graph::GraphicsContext *context);
        void Shutdown();

        bool IsReady() const { return pipeline_ != nullptr; }

        /// 跑一次统一阈值 cut 并对拍。`work_item` 的 `descriptor_first` 必须是**探针本地口径**（见实现）。
        bool Run(const graph::ClusterGeometryData &clusters,
                 const graph::ssbo::ClusterWorkItem &work_item,
                 float threshold,
                 ClusterCutProbeResult &result);

        /// 跑一次相机 cut（NF → 闭包 → cut 三趟）并与 CPU 参考 cut 逐 ID 对拍（§4.2f）。
        /// 探针按 `camera` 覆写 work item 副本的 `view_error_scale` 与 `Ortho` 位，调用方无需预填；
        /// CPU oracle 使用与 GPU **同一口径**的量化后参数（float 化的 eye/scale/near/thr 与定点 px），
        /// 两侧只剩 float/double 求值差异，由 `decision_margin` 门槛把关。
        bool RunCamera(const graph::ClusterGeometryData &clusters,
                       const graph::ssbo::ClusterWorkItem &work_item,
                       const graph::ClusterCameraParams &camera,
                       ClusterCutProbeResult &result);

    private:
        /// 共用的「上传 → 派发 → 回读 → 对拍」段；`camera_mode` 决定是否先跑 NF 与闭包两趟。
        bool RunGpu(const graph::ClusterGeometryData &clusters,
                    const graph::ssbo::ClusterWorkItem &work_item,
                    uint32_t capacity,
                    const hgl::ValueArray<graph::ssbo::ClusterSelectedRow> &ref_rows,
                    bool camera_mode,
                    float threshold,
                    const graph::ClusterCameraParams *camera,
                    ClusterCutProbeResult &result);

        graph::GraphicsContext *context_ = nullptr;
        graph::ComputePipeline *pipeline_ = nullptr;         ///< cluster_cut.comp
        graph::ComputePipeline *pipeline_nf_ = nullptr;      ///< cluster_group_nf.comp
        graph::ComputePipeline *pipeline_closure_ = nullptr; ///< cluster_closure.comp
    };
}//namespace hgl::ecs
