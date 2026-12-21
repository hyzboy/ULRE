#pragma once

#include <hgl/scene/geo/ClusterReferenceCut.h>
#include <hgl/scene/geo/MeshletGeometryData.h>
#include <hgl/scene/ssbo/ClusterRows.h>
#include <hgl/scene/ssbo/ClusterSelectionRows.h>
#include <hgl/scene/ssbo/ClusterWorkItem.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VK.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/core/ResourceHandle.h>

#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class GraphicsContext;
    class BufferManager;
}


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
* `RunCameraBatch()`（C3-3，contract §4.2f）把 2~`kProbeMaxBatchItems` 个 Geometry 放进
* **同一次派发**：先 `SetPoolSource()` 指向 C1 已上传的全局池基址/容量，WorkItem 的三个
* `*_first` 就是池内绝对行号（非零基址）；三趟核按 work item 索引取各自的 NF 条带，
* 输出缓冲按 capacity 分段。除逐 ID 对拍外还自证区间不重叠：每条 selected 行必须能唯一
* 归属到一个 work item（`instance_row`/`part_row`），且各段之和 == header 总数。
*
* 不做什么：不进世界状态、不写 GlobalSSBO 池（池只读）、不改任何绘制路径 —— 可写缓冲是
* 探针私有的，用完即销毁，因此跑与不跑对画面零影响（这一点由示例的判据帧摘要守住）。
*
* `pool_.l2w` 非空（阶段 C3-W5，contract §4.2g）时，NF 判定改用**逐实例 LocalToWorld**：
* 矩阵表由探针上传到私有 GPU 缓冲，行号 = `l2w_base_row + work_item.instance_row`，
* CPU oracle 走同一行的矩阵（double 化）。因此同一份 Geometry 的不同实例可以在同一次
* 派发里得到**互不相同**的 cut 集，且仍与 CPU 逐 ID 相等 —— 这正是阶段 C 世界状态接入的
* 最小可验证形态。缩放口径使用线性 3×3 的 Frobenius 范数保守上界（C3 仿射判据），
* 支持非均匀缩放、剪切与反射；非有限/非仿射/退化矩阵按非法输入保守置真。
*
* `RunGpuGenChain()`（阶段 C3-W6，contract §4.2h）再往前一步：work item 表**不再由宿主喂**，
* 而是由 `ClusterWorkItemGen` 在**同一个命令缓冲**里 GPU 生成，NF/闭包/cut 通过
* `addr_wi_count` 计数门控消费它。这验证的是「容量 vs 活行」两件事：派发网格只能按**容量**
* 上界开，核内按计数表收敛；派发边界（`maxComputeWorkGroupCount`）与溢出（整批作废）都必须在
* 真机上自证，否则一旦接入生产就是静默的半批。可写状态始终留在生成核的帧槽里，
* **不进** `GlobalAddresses`。
*/
namespace hgl::ecs
{
    class ClusterWorkItemGen;   // §4.2h：cut 链可消费它的帧槽流（本头只持指针）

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

    /// C3-3（contract §4.2f）：真实共享池来源。填了它，探针不再自建 meta/group 私有副本，
    /// 而是直接读 C1 上传到全局池的区间（WorkItem 的 `cluster_first/group_first/descriptor_first`
    /// 必须是该几何在池里的**非零**基址，由 `BuildClusterWorkItem` 保证）。
    /// `addr_meta == 0` = 未设置，退回 C3b-2 的探针本地口径（基址恒 0）。
    ///
    /// W5（contract §4.2g）追加逐实例 LocalToWorld 表：`l2w != nullptr` ⇒ NF 判定改用
    /// `mats[l2w_base_row + work_item.instance_row]`（与生产 `WorldAddresses::addr_l2w` 同一寻址
    /// 口径），CPU oracle 用同一行的 double 化矩阵，两侧只差求值精度。
    struct ClusterCutProbePool
    {
        uint64_t addr_meta = 0;           ///< GlobalAddresses::addr_cluster_meta_pool
        uint64_t addr_group = 0;          ///< addr_cluster_group_pool
        uint64_t addr_descriptor = 0;     ///< addr_cluster_descriptor_pool
        uint32_t meta_capacity = 0;       ///< 池行数上限（区间越界自证）
        uint32_t group_capacity = 0;
        uint32_t descriptor_capacity = 0;

        /// §4.2g：逐实例矩阵表（宿主内存，**列主序 float**，16 个/行 = GPU `mat4` 逐字节同布局）。
        /// 非空 ⇒ 本批走逐实例路径；探针把它上传到私有 GPU 缓冲再派发。
        /// 表的生命周期由调用方保证（至少覆盖到 `Run*Batch*` 返回）。
        const float *l2w = nullptr;
        uint32_t l2w_rows = 0;            ///< 表总行数（含 `l2w_base_row` 之前的保留行）
        uint32_t l2w_base_row = 0;        ///< `instance_row == 0` 对应的表行（非零 ⇒ 逼出偏移错误）

        /// §4.2h（W6）：`ClusterGeometryBasePool` 的**宿主镜像**（行号 = geometry_id）。
        /// 只有 GPU 生成链口径需要它：派发前用它跑 `ClusterWorkItemGen::BuildReference`
        /// 预测发射表，从而把 NF/selected 缓冲**按容量**开够（活行数提交前宿主不知道）。
        /// `RunGpuGenChain` 不用它则保持空指针。
        const scene::ssbo::ClusterGeometryBaseRow *base_rows = nullptr;
        uint32_t base_rows_count = 0;     ///< 镜像行数（= 池容量，geometry_id 越界即 rejected）
        uint64_t addr_geometry_base = 0;  ///< GlobalAddresses::addr_cluster_geometry_base_pool
    };

    /// 一批里的一个 work item 及其 CPU 同源数据（对拍用）。
    struct ClusterCutProbeItem
    {
        const scene::ClusterGeometryData *clusters = nullptr;
        scene::ssbo::ClusterWorkItem work_item{};
    };

    /// 多 work item 批次的结果：逐项对拍 + 跨项串扰诊断。
    struct ClusterCutProbeBatch
    {
        bool ran = false;
        bool equal = false;               ///< 所有项都逐 ID 相等，且无串扰
        const char *error = nullptr;      ///< 首个失败原因（静态串）

        uint32_t item_count = 0;
        uint32_t capacity = 0;            ///< selected 表容量（各项上界之和）
        uint32_t gpu_total = 0;           ///< header.selected_count
        uint32_t gpu_overflow = 0;        ///< header.overflow_flags
        uint32_t partition_sum = 0;       ///< 各项命中行数之和，必须 == gpu_total
        uint32_t foreign_rows = 0;        ///< instance/part 不属于任何 work item 的行
        uint32_t duplicate_rows = 0;      ///< 同一 (instance,part,cluster_index) 重复出现
        uint32_t diag_illegal = 0;        ///< diag[1] + diag[2]
        uint32_t gpu_closure_flips = 0;   ///< diag[0]，整批闭包翻转总数，必须 == Σ 逐项 closure_flips
        hgl::ValueArray<ClusterCutProbeResult> items;   ///< 与输入同序
        /// 注：逐项的 `gpu_closure_flips/gpu_diag_illegal` 是单几何口径字段，批次里保持 0；
        /// 批级诊断看上面两个字段。

        /// §4.2h：仅 GPU 生成链（`RunGpuGenChain`）填充。`gen_overflow != 0` ⇒ 整批作废，
        /// 宿主在提交**之前**无从得知，只能事后观察 —— 这正是链式口径必须带计数门控的原因。
        uint32_t gen_count = 0;           ///< 生成核 values[0]：实际发射行数
        uint32_t gen_overflow = 0;        ///< 生成核 values[1]：被丢弃行数
        uint32_t gen_rejected = 0;        ///< 生成核 values[3]：非法候选行数
        uint32_t gen_capacity = 0;        ///< 生成核 values[2]：发射表容量
    };

    /// §4.2h：把 `ClusterWorkItemGen` 的帧槽流接进 cut 链的参数。
    /// 非空 ⇒ cut 的 `addr_work_item` 指向 GPU 生成的发射表，`addr_wi_count` 指向其计数表，
    /// 派发 y 维按**容量**上界、核内按计数表收敛到活行（`ClusterWorkItemLive`）。
    struct ClusterCutProbeGenChain
    {
        ClusterWorkItemGen *gen = nullptr;    ///< 已对本 slot 完成 StreamPrepare
        uint32_t slot = 0;
        uint32_t work_item_capacity = 0;      ///< 发射表容量 = 派发 y 维上界
    };

    class ClusterCutProbe
    {
    public:
        ClusterCutProbe() = default;
        ~ClusterCutProbe();

        ClusterCutProbe(const ClusterCutProbe &) = delete;
        ClusterCutProbe &operator=(const ClusterCutProbe &) = delete;

        /// 建 compute 管线（从 ShaderLibrary 现编 `module/cluster/cluster_cut.comp`）。
        bool Init(scene::GraphicsContext *context);
        void Shutdown();

        /// A failed wait retains private resources. Keep the context, shared pool, and, for
        /// chains, the original generator alive until this succeeds; timeout must be finite.
        bool WaitPending(ClusterWorkItemGen *gen, uint64_t timeout_ns);
        bool HasPending() const { return pending_.queue != nullptr; }

        bool IsReady() const { return pipeline_ != nullptr; }

        /// 切到真实共享池口径（C3-3）。必须在 Run*/RunCameraBatch* 之前调用。
        void SetPoolSource(const ClusterCutProbePool &pool) { pool_ = pool; }
        const ClusterCutProbePool &GetPoolSource() const { return pool_; }

        /// 跑一次统一阈值 cut 并对拍。`work_item` 的 `descriptor_first` 必须是**探针本地口径**（见实现）。
        bool Run(const scene::ClusterGeometryData &clusters,
                 const scene::ssbo::ClusterWorkItem &work_item,
                 float threshold,
                 ClusterCutProbeResult &result);

        /// 跑一次相机 cut（NF → 闭包 → cut 三趟）并与 CPU 参考 cut 逐 ID 对拍（§4.2f）。
        /// 探针按 `camera` 覆写 work item 副本的 `view_error_scale` 与 `Ortho` 位，调用方无需预填；
        /// CPU oracle 使用与 GPU **同一口径**的量化后参数（float 化的 eye/scale/near/thr 与定点 px），
        /// 两侧只剩 float/double 求值差异，由 `decision_margin` 门槛把关。
        /// compare_exact_boundary 仅用于输入可精确表示且具有独立预期结果的边界测试。
        bool RunCamera(const scene::ClusterGeometryData &clusters,
                       const scene::ssbo::ClusterWorkItem &work_item,
                       const scene::ClusterCameraParams &camera,
                       ClusterCutProbeResult &result,
                       bool compare_exact_boundary = false);

        /// C3-3：**多个 Geometry 同批**跑相机 cut（一个命令缓冲、一张 selected 表、work_item 多行）。
        /// 相机参数整批共用（push constant 本就是批口径）；逐项差异只来自 WorkItem
        /// （基址 / instance_row / part_row / view_error_scale / Ortho 位）。
        /// 逐项与 CPU 对拍，并额外校验：命中行可按 (instance_row,part_row) 完整划分、
        /// 无外来行、无重复项 ⇒ 证明非零基址下多几何互不串扰。
        bool RunCameraBatch(const hgl::ValueArray<ClusterCutProbeItem> &items,
                            const scene::ClusterCameraParams &camera,
                            ClusterCutProbeBatch &batch);

        /// C3-3：同上的统一阈值版本（只跑 cut 一趟，逐项 `BuildClusterReferenceCut` 对拍）。
        /// 同样要求 `SetPoolSource()` 已生效 —— 非零基址下多几何区间互不串扰。
        bool RunUniformBatch(const hgl::ValueArray<ClusterCutProbeItem> &items,
                             float threshold,
                             ClusterCutProbeBatch &batch);

        /// §4.2h（C3-W6）：**GPU 生成链** —— `ClusterWorkItemGen` 的派发与 NF/闭包/cut 在
        /// **同一个命令缓冲、同一次提交**里完成，cut 直接消费 GPU 发射的 work item 表。
        ///
        /// 与 `RunCameraBatch` 的差别：`items` 不再上传（cut 读的是 GPU 生成的表），
        /// 只用于**派发前**的容量估算与区间自证 —— GPU 发射的行数宿主在提交前无从得知，
        /// 所以选表/派发边界必须按 `work_item_capacity` 而非 `items.GetCount()` 算。
        /// 派发前先用 `ClusterWorkItemGen::BuildReference` 生成宿主侧预测表：它既给出
        /// 容量口径，又让「GPU 发射集 == 预测发射集」本身成为一条判据。
        ///
        /// 溢出（生成核 `overflow > 0`）⇒ 整批作废：`batch.error` 置位、`equal=false`；
        /// 示例据此额外验证「被截断的集合仍然逐 ID 自洽」，即不作废就会静默错。
        bool RunGpuGenChain(ClusterWorkItemGen &gen,
                            uint32_t slot,
                            const hgl::ValueArray<ClusterCutProbeItem> &items,
                            const scene::ClusterCameraParams &camera,
                            uint32_t work_item_capacity,
                            ClusterCutProbeBatch &batch);

    private:
        struct PendingDispatch
        {
            ::hgl::render::vulkan::Queue *queue = nullptr;
            ::hgl::render::vulkan::Buffer *work_item = nullptr;
            ::hgl::render::vulkan::Buffer *meta = nullptr;
            ::hgl::render::vulkan::Buffer *group = nullptr;
            ::hgl::render::vulkan::Buffer *selected = nullptr;
            ::hgl::render::vulkan::Buffer *header = nullptr;
            ::hgl::render::vulkan::Buffer *nf = nullptr;
            ::hgl::render::vulkan::Buffer *diag = nullptr;
            ::hgl::render::vulkan::Buffer *l2w = nullptr;
            ::hgl::render::vulkan::Buffer *params = nullptr;
            BufferHandle work_item_handle;
            BufferHandle meta_handle;
            BufferHandle group_handle;
            BufferHandle selected_handle;
            BufferHandle header_handle;
            BufferHandle nf_handle;
            BufferHandle diag_handle;
            BufferHandle l2w_handle;
            BufferHandle params_handle;
            ::hgl::render::vulkan::CommandBuffer *cmd = nullptr;   ///< owning：探针自建引擎 compute CB（§83.4）
            ::hgl::render::vulkan::GpuSubmissionToken token;         ///< 本次提交凭据（等待失败保留路径据此收敛）
            uint32_t slot = 0;
            bool chain = false;
        };

        /// 批次公共段：`RunCameraBatch` / `RunUniformBatch` / `RunGpuGenChain` 的实现体
        /// （逐项 CPU 参考集 → 一次派发 → 划分与串扰自证）。`camera` 仅在 `camera_mode` 下使用。
        /// `chain` 非空（§4.2h）⇒ 派发口径改为「GPU 生成表 + 容量上界」，selected/NF 缓冲
        /// 按容量开；CPU 参考集仍按 `items` 算（预测集必须与 `items` 一致，否则整批判负）。
        bool RunBatchCommon(const hgl::ValueArray<ClusterCutProbeItem> &items,
                            bool camera_mode,
                            float threshold,
                            const scene::ClusterCameraParams *camera,
                            ClusterCutProbeBatch &batch,
                            const ClusterCutProbeGenChain *chain = nullptr);

        /// 派发段（C3-3 抽出，单/多 work item 共用）：上传或指向共享池 → 一趟或三趟 → 回读。
        /// `diag_out` 由调用方提供 4 个 uint32；非相机模式不写。失败时 `why` 指向静态串。
        /// `chain` 非空（§4.2h）⇒ 不上传 `items` 的 work item 表，改为在同一命令缓冲里先录
        /// 生成核派发 + 屏障，cut 读 GPU 发射表并按计数表收敛；此时必须处于共享池口径。
        bool Dispatch(const ClusterCutProbeItem *items,
                      uint32_t item_count,
                      bool camera_mode,
                      float threshold,
                      const scene::ClusterCameraParams *camera,
                      uint32_t selected_capacity,
                      uint32_t nf_stride,
                      hgl::ValueArray<scene::ssbo::ClusterSelectedRow> &rows_out,
                      scene::ssbo::ClusterSelectionHeader &header_out,
                      uint32_t *diag_out,
                      const char *&why,
                      const ClusterCutProbeGenChain *chain = nullptr);

    private:
        /// 共用的「上传 → 派发 → 回读 → 对拍」段；`camera_mode` 决定是否先跑 NF 与闭包两趟。
        bool RunGpu(const scene::ClusterGeometryData &clusters,
                    const scene::ssbo::ClusterWorkItem &work_item,
                    uint32_t capacity,
                    const hgl::ValueArray<scene::ssbo::ClusterSelectedRow> &ref_rows,
                    bool camera_mode,
                    float threshold,
                    const scene::ClusterCameraParams *camera,
                    ClusterCutProbeResult &result);

        scene::GraphicsContext *context_ = nullptr;
        scene::BufferManager *buffer_manager_ = nullptr;
        ::hgl::render::vulkan::ComputePipeline *pipeline_ = nullptr;         ///< cluster_cut.comp
        ::hgl::render::vulkan::ComputePipeline *pipeline_nf_ = nullptr;      ///< cluster_group_nf.comp
        ::hgl::render::vulkan::ComputePipeline *pipeline_closure_ = nullptr; ///< cluster_closure.comp

        /// 三核的本体身份（建管线时由 `HandleOfComputePipeline` 取得）：
        /// 派发前据此登记 Read 用途，裸 `::hgl::render::vulkan::ComputePipeline*` 在退休侧不可见。
        PipelineHandle pipeline_handle_;
        PipelineHandle pipeline_nf_handle_;
        PipelineHandle pipeline_closure_handle_;
        PendingDispatch pending_;
        ClusterCutProbePool pool_;                           ///< 非零 ⇒ 读真实共享池（C3-3）
    };
}//namespace hgl::ecs
