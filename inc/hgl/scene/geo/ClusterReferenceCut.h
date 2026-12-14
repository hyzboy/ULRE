#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/scene/geo/MeshletGeometryData.h>
#include <hgl/scene/geo/ClusterSelectionBuilder.h>
#include <hgl/scene/ssbo/ClusterSelectionRows.h>
#include <hgl/scene/ssbo/ClusterWorkItem.h>
#include <hgl/type/String.h>

#include <cstdint>

/**
* 阶段 C3（参考 cut，CPU 侧）：按 contract §4 的**唯一选择规则**从 DAG 里选出本视图的 cluster 集。
*
*   selected(x) ⇔ groups[owner_group(x)].error > T
*                 ∧ (refined_group(x) == none ∨ groups[refined_group(x)].error <= T)
*
* 该规则是 GPU compute cut（C3b）的对拍基线：同一 T 下两侧的选中集合必须**逐 ID 相等**
* （contract §6.18：不依赖任何追加顺序），因此这里输出**按 cluster ID 升序**，
* 且每个选中项都过 `CheckClusterItemMapping`（`descriptor_row == descriptor_first + cluster_index`）。
*
* 与 C2 的 ABI 完全一致：本函数只负责「填 Selected + 统计」，不写 Visible、不碰设备。
*/
namespace hgl::scene
{
    /// 参考 cut 的统计（对拍与报告用）
    struct ClusterCutStats
    {
        uint32_t selected_clusters = 0;   ///< 选中 cluster 数
        uint32_t selected_triangles = 0;  ///< 选中集合的三角形总数（= 该 cut 的绘制量）
        uint32_t leaf_selected = 0;       ///< 其中 refines == none（叶）的数量
        uint32_t coarse_selected = 0;     ///< 其中粗层数量
        uint32_t max_depth = 0;           ///< 选中集合里出现过的最大深度

        // ── C3-1 追加（contract §4.2e）：覆盖与闭合指标，统一阈值路径同样填充 ──
        uint64_t tri_leaf = 0;            ///< 全部叶 cluster 的三角形数（覆盖上限）
        uint64_t tri_lowest = 0;          ///< 全部 terminal 组成员的三角形数（覆盖下限）
        uint32_t closure_flips = 0;       ///< 单调闭包补真的组数（统一阈值必为 0）
        uint32_t hole_leaves = 0;         ///< 合法替代：被替代成空组的成员数
        uint32_t double_removals = 0;     ///< 合法替代：同一成员被重复移除
        uint32_t double_additions = 0;    ///< 合法替代：同一粗 cluster 被重复加入
        uint32_t duplicate_leaves = 0;    ///< double_removals + double_additions
        uint32_t substitute_mismatches = 0;///< 替代活动集与 flat 规则不一致的 cluster 数
        bool valid = false;               ///< 无空洞、无重复、无失配
        AnsiString first_violation;       ///< 首个违规说明（空 = 无违规）
        uint32_t violation_index = 0xFFFFFFFFu; ///< 违规相关的 group 下标
    };

    /// 单条选中判据（`T` = 世界误差阈值，与报告里的 `thr=` 同一单位）。
    bool IsClusterSelectedAtThreshold(const ClusterGeometryData &clusters,
                                     uint32_t cluster_index, float threshold);

    /// 生成参考 cut：结果写入 `rows[0..selected_clusters)`（按 cluster ID 升序）。
    /// `work_item` 提供身份与池基址（`descriptor_row = descriptor_first + cluster_index`）。
    /// 容量不足 ⇒ 不写入任何行、返回 false（`error` = "选中集合超过容量"）。
    ClusterAbiResult BuildClusterReferenceCut(const ClusterGeometryData &clusters,
                                             float threshold,
                                             const ssbo::ClusterWorkItem &work_item,
                                             uint32_t capacity,
                                             ssbo::ClusterSelectedRow *rows,
                                             ClusterCutStats &stats);

    /// 参考 cut 的**合法性自证**（C3 的第二半）：每个选中项都满足单条判据，
    /// 且 ID 严格升序、无重复、每个 descriptor_row 映射正确。
    ClusterAbiResult VerifyClusterReferenceCut(const ClusterGeometryData &clusters,
                                              float threshold,
                                              const ssbo::ClusterWorkItem &work_item,
                                              const ssbo::ClusterSelectedRow *rows,
                                              uint32_t count);

    /// GPU 侧（C3b）与 CPU 参考 cut 的对拍报告。
    ///
    /// 判据 = **集合相等**，不看追加顺序（contract §6.18：GPU 侧靠 atomicAdd 追加，
    /// 顺序天然不稳定，用顺序判失败会随机假红）。
    struct ClusterCutParityReport
    {
        bool equal = false;              ///< 两个集合完全一致
        uint32_t missing = 0;            ///< 参考集有、GPU 集没有的项
        uint32_t extra = 0;              ///< GPU 集多出来的项
        uint32_t descriptor_mismatch = 0;///< 同一 cluster ID 但 descriptor_row 不同
    };

    /// 对拍两个 cut（按 (instance_row, part_row, cluster_index) 三元组建键；两侧各自内部排序）。
    ClusterCutParityReport CompareClusterCutSets(const ssbo::ClusterSelectedRow *gpu_rows,
                                                uint32_t gpu_count,
                                                const ssbo::ClusterSelectedRow *reference_rows,
                                                uint32_t reference_count);

    // ─────────────────────────────────────────────────────────────────────────
    // C3-1（contract §4.2e）：相机驱动的逐组判定 + 单调闭包 + 合法替代审计。
    //
    // 与离线 oracle（`src/Tools/GLTFConvert/lod/ClusterLodOracle.*`）**同语义、独立实现**：
    // 引擎侧不得引用工具链头文件，两侧只在「同一 DAG + 同一相机下集合逐 ID 相等」上互相印证。
    // 统一阈值路径（上面的 BuildClusterReferenceCut）不闭包即合法（§6.22）；
    // 相机路径**必须**闭包，否则链上出现「粗端假、细端真」会同时留下空洞与重复覆盖。
    // ─────────────────────────────────────────────────────────────────────────

    /// 逐组像素判定所需的最小相机信息（不做任何矩阵求解，调用方负责取出 world 空间量）。
    struct ClusterCameraParams
    {
        double eye[3] = { 0.0, 0.0, 0.0 };  ///< 世界空间视点
        double forward[3] = { 0.0, 0.0, 0.0 }; ///< 必须由调用方提供世界空间相机前向
        double scale = 1.0;                 ///< 几何局部 → 世界的一致缩放 s（`l2w` 非空时忽略）
        double proj11 = 1.0;                ///< projection[1][1]（判定内部取绝对值）
        double viewport_height = 1080.0;    ///< 视口高度（像素）
        double near_plane = 0.01;           ///< 近裁剪面距离
        float pixel_threshold = 1.0f;       ///< 目标像素误差
        bool ortho = false;                 ///< 正交：去掉距离分母
        /// 阶段 C3-W5（contract §4.2g）：本 work item 实例的 LocalToWorld，
        /// **列主序 16 double**（与 `LocalToWorldDataRef.mats` 逐字节同布局）。
        /// 非空 ⇒ 世界球心 = M·(center,1)，半径和误差乘以 Frobenius 范数保守上界。
        /// 为空 ⇒ 退回上面的 `scale`（C3-2 冻结口径，逐位与旧实现一致）。
        const double *l2w = nullptr;

        /// 有限性与正性逐字段检查（§4.2e 表）；不合法时调用方必须拒绝选择而不是猜。
        /// `l2w` 非空时还要求有限、仿射且线性部分非退化（§4.2g）。
        bool IsValid() const;

        /// `|proj11| * viewport_height * 0.5`（半屏高像素 / 误差单位）。无效参数返回 0。
        double PixelScale() const;
    };

    /// group 的派生索引：M(g)/R(g) 反向 CSR + 按 depth 由细到粗的组序。
    /// 只从 `metas` 推导（不依赖 loader 填的 member 区间），闭包与替代审计共用。
    struct ClusterGroupIndex
    {
        hgl::ValueArray<uint32_t> producer_offsets;  ///< group_count + 1，M(g) 桶界
        hgl::ValueArray<uint32_t> producer_clusters; ///< owner_group == g 的 cluster 下标
        hgl::ValueArray<uint32_t> consumer_offsets;  ///< group_count + 1，R(g) 桶界
        hgl::ValueArray<uint32_t> consumer_clusters; ///< refined_group == g 的 cluster 下标
        hgl::ValueArray<uint32_t> order_fine_first;  ///< group 下标，depth 由细到粗
        uint32_t group_count = 0;

        bool Build(const ClusterGeometryData &clusters);
        void Clear();

        uint32_t ProducerBegin(uint32_t group) const { return producer_offsets[int(group)]; }
        uint32_t ProducerEnd(uint32_t group) const { return producer_offsets[int(group) + 1]; }
        uint32_t ConsumerBegin(uint32_t group) const { return consumer_offsets[int(group)]; }
        uint32_t ConsumerEnd(uint32_t group) const { return consumer_offsets[int(group) + 1]; }
    };

    /// 16.16 定点编码 `view_error_scale`（= `PixelScale()`）；`overflowed` 报告是否饱和。
    uint32_t EncodeViewErrorScale(double pixel_scale, bool *overflowed = nullptr);
    double DecodeViewErrorScale(uint32_t encoded);

    /// 统一阈值 NF：`nf[g] = terminal(g) || groups[g].error > threshold`。
    /// `threshold` 必须有限且 `< FLT_MAX`（§4：FLT_MAX 是 terminal 标记，不是阈值）。
    bool ComputeClusterNeedsFinerUniform(const ClusterGeometryData &clusters,
                                         float threshold,
                                         hgl::ValueArray<uint8_t> &needs_finer,
                                         AnsiString &error);

    /// 相机 NF：§4.2e 公式（double 中间量）。误差球字段非有限/为负 ⇒ 硬错误返回 false。
    /// 结果**不保证单调**，必须再过 `MonotoneClusterClosure` 才能生成 cut。
    bool ComputeClusterNeedsFinerCamera(const ClusterGeometryData &clusters,
                                        const ClusterCameraParams &camera,
                                        hgl::ValueArray<uint8_t> &needs_finer,
                                        AnsiString &error);

    /// 相机逐组判定与阈值的最小相对余量 `|pixel-thr| / max(|pixel|,|thr|,1)`（§4.2f 可比性门槛）。
    /// terminal 组与被近裁剪面强制判真的组不参与（两侧口径一致，余量视作无穷大）。
    /// 返回 `1.0` 表示没有由数值决定的组；相机参数或误差球字段非法返回 `-1.0`。
    /// GPU 用 float 中间量、CPU 用 double，余量过小（`< 1e-4`）时对拍不等价于实现错误 —— 
    /// 这种用例必须换相机/阈值重挑，不许放宽成「允许少量不一致」。
    double ClusterCameraDecisionMargin(const ClusterGeometryData &clusters,
                                       const ClusterCameraParams &camera,
                                       uint32_t *group_out = nullptr);

    /// 用例挑选辅助（不参与运行时路径）：把该相机下**由数值决定**的组的像素误差收集成升序数组。
    /// `terminal` 组与被近裁剪面强制判真的组不进数组（两侧口径天然一致，不需要余量）。
    /// 探针/测试据此在「最大相对间隙」处取阈值，避开 CPU(double)/GPU(float) 判定贴边的假阳性。
    /// 相机参数非法或误差球字段非法 ⇒ 返回 false 并写 `error`；数组可能为空（全部是终态组）。
    bool CollectClusterCameraPixelErrors(const ClusterGeometryData &clusters,
                                         const ClusterCameraParams &camera,
                                         hgl::ValueArray<double> &pixel_sorted,
                                         AnsiString &error);

    /// 沿消费边向粗侧闭合到最小不动点，返回补真的组数（单调算子 ⇒ 与迭代顺序无关）。
    uint32_t MonotoneClusterClosure(const ClusterGeometryData &clusters,
                                    const ClusterGroupIndex &index,
                                    hgl::ValueArray<uint8_t> &needs_finer);

    /// 相机 cut：NF + 闭包 + flat 选择 + 合法替代审计，输出按 cluster ID 升序。
    /// 与统一阈值版同为「全有或全无」：容量不足 ⇒ 不写任何行。
    ClusterAbiResult BuildClusterCameraCut(const ClusterGeometryData &clusters,
                                           const ClusterCameraParams &camera,
                                           const ssbo::ClusterWorkItem &work_item,
                                           uint32_t capacity,
                                           ssbo::ClusterSelectedRow *rows,
                                           ClusterCutStats &stats);
}//namespace hgl::scene
