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

        /// 跑一次 cut 并对拍。`work_item` 的 `descriptor_first` 必须是**探针本地口径**（见实现）。
        bool Run(const graph::ClusterGeometryData &clusters,
                 const graph::ssbo::ClusterWorkItem &work_item,
                 float threshold,
                 ClusterCutProbeResult &result);

    private:
        graph::GraphicsContext *context_ = nullptr;
        graph::ComputePipeline *pipeline_ = nullptr;
    };
}//namespace hgl::ecs
