#pragma once

#include <hgl/common/RenderOptions.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/scene/ssbo/ClusterRows.h>
#include <hgl/scene/ssbo/ClusterWorkItem.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSubmitResult.h>

#include <cstdint>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class GraphicsContext;
    class BufferManager;
}


/**
* 阶段 C3-W5（contract §4.2g）：Cluster work item **生成核**宿主侧封装。
*
* 做什么：把「只有身份、没有基址」的候选行（instance_row / part_row / geometry_id /
* entity_index / material_variant / view_error_scale / Ortho 位）交给
* `module/cluster/cluster_work_item_gen.comp`，由 GPU 按 `geometry_id` 查
* **二号一号双表**（`ClusterGeometryBasePool`，行号 = geometry_id，与 `MeshDrawParams`
* 同一 ID 空间）一次性填出可直接派发 cut 的**绝对基址行**：
*
*   cluster_first/count, group_first/count, descriptor_first ← 基址行
*   flags = HasLod | (候选携带的 Ortho 位)                      ← 只有 HasDag 才发射
*
* 为什么单独一个核（而不是在 cut 里现场查表）：cut 的 dispatch 是
* `ceil(cluster_count/64) × work_item_count`，基址必须在派发**之前**就确定；而且
* 候选→发射是一次「压实」（要 atomicAdd 占位），与逐 cluster 判定是两个独立生命周期，
* 分开才能各自与 CPU 参考对拍。
*
* 计数缓冲与生产侧 `MeshletWorkItemCountRef` 同形状（4×u32 / 16B 对齐），多占用一位：
*   `[count, overflow, capacity, rejected]`
*   · count    已发射行数（可 > capacity，表示溢出）
*   · overflow 容量不足被丢弃的行数；>0 ⇒ 整批作废（§4.2g）
*   · capacity 调用方预置，核内只读
*   · rejected 候选本身非法（自带基址 / geometry_id 越界或为 0 / HasDag 但计数为 0）
* 「该几何没有 DAG」不算 rejected，那是正常跳过（走 leaf-only 旧路径）。
*
* 不做什么：不接主渲染消费（Phase D）、不碰 `entity_gpu_cull.glsl`、不依赖
* `GPUCullSystem`。
*
* 可写状态的生命周期（§4.2h，两种模式）：
*   · `Run()` —— 缓冲**每次调用私有**，派发完即销毁 ⇒ 天然不跨帧、不跨世界复用。
*   · `Stream*()` —— 单提交切片常驻，供「生成核 + cut 链」**同一次
*     提交**消费。当前状态机只支持由本类提交的单次命令缓冲；必须通过 `StreamSubmit`
*     提交、以原队列完成证明退役，不能通过其他途径提交或复用所录制命令。生产帧的
*     提交绑定、共享几何寿命和关闭处理尚未完成，不可用于生产帧。
*/
namespace hgl::ecs
{
    /// 一次生成的输入（全部是宿主内存；本类不持有所有权）
    struct ClusterWorkItemGenInput
    {
        const scene::ssbo::ClusterWorkItem *candidates = nullptr;
        uint32_t candidate_count = 0;

        /// 发射表容量。保守上界 = candidate_count（一条候选最多发射一行），
        /// 传更小的值可用来**注入溢出**并验证整批作废口径。
        uint32_t capacity = 0;

        /// `GlobalAddresses::addr_cluster_geometry_base_pool`（当前帧槽的池基址）
        uint64_t addr_geometry_base = 0;
        /// 基址表可行数 = MeshDrawParams 池容量（geometry_id 越界即 rejected）
        uint32_t geometry_base_capacity = 0;
    };

    /// 生成结果：计数表镜像 + 发射行回读（前 min(count,capacity) 行）
    struct ClusterWorkItemGenResult
    {
        bool ran = false;                 ///< 管线/dispatch/回读是否全部成功
        const char *error = nullptr;      ///< 失败原因（静态串）

        uint32_t candidate_count = 0;
        uint32_t count = 0;               ///< values[0]
        uint32_t overflow = 0;            ///< values[1]
        uint32_t capacity = 0;            ///< values[2]
        uint32_t rejected = 0;            ///< values[3]
        bool overflowed = false;          ///< count > capacity（整批应作废）

        /// 发射表内容：**整段** capacity 行回读。前 min(count,capacity) 行是核写入的结果，
        /// 之后的行必须仍是调用方预置的 0xDEADBEEF 哨兵（据此自证「没多写一行」）。
        /// 行序由核内 atomicAdd 抢槽决定，跨 invocation 不确定 ⇒ 对拍与消费一律按身份
        /// (instance_row, part_row) 配对，禁止按行号比较（§4.2g）。
        hgl::ValueArray<scene::ssbo::ClusterWorkItem> emitted;
    };

    /// §4.2h 一个帧槽的生成流：地址 + 容量快照（宿主侧只读，供 cut 链填 push）
    struct ClusterWorkItemGenStreamDesc
    {
        uint64_t addr_candidate = 0;  ///< 候选表（本核只读，回读可用于「输入未被改写」自证）
        uint64_t addr_emitted = 0;    ///< 发射表：cut 链的 `addr_work_item`
        uint64_t addr_count = 0;      ///< 计数表：cut 链的 `addr_wi_count`
        uint32_t candidate_count = 0;
        uint32_t capacity = 0;
        bool prepared = false;        ///< 本槽已 StreamPrepare 且尚未释放
    };

    class ClusterWorkItemGen
    {
    public:
        /// 单批候选上限（示例/C 阶段规模足够；真机接入按 frame-slot 容量重定）
        static constexpr uint32_t kMaxCandidates = 4096u;

        /// 常驻帧槽数：与在飞帧上限一致（§4.2h）
        static constexpr uint32_t kStreamSlots = 1u;

        /// 一行的字数（发射表按字预置哨兵）
        static constexpr uint32_t kEmittedWordsPerRow =
            uint32_t(sizeof(scene::ssbo::ClusterWorkItem) / sizeof(uint32_t));

        ClusterWorkItemGen() = default;
        ~ClusterWorkItemGen();

        ClusterWorkItemGen(const ClusterWorkItemGen &) = delete;
        ClusterWorkItemGen &operator=(const ClusterWorkItemGen &) = delete;

        /// 现编 `module/cluster/cluster_work_item_gen.comp` 建管线（48B push）。
        bool Init(scene::GraphicsContext *context);
        void Shutdown();

        bool IsReady() const { return pipeline_ != nullptr; }

        /// 跑一次生成派发并回读。`result` 先被重置。
        bool Run(const ClusterWorkItemGenInput &in, ClusterWorkItemGenResult &result);

        /// Recover private resources retained after Run's fence wait failed.
        bool RunWaitPending(uint64_t timeout_ns);

        /// CPU 侧同规则生成（与 `cluster_work_item_gen.comp` 一一对应），用于对拍。
        /// `base_rows` 是基址表的宿主镜像（`::hgl::render::vulkan::ActiveRowPool::RowCPU` 那一侧），
        /// 与 GPU 读到的是同一份已上传数据 ⇒ 两侧只差求值顺序，不差数据。
        /// 只填 `count/overflow/rejected/emitted`（capacity 与 candidate_count 由调用方给定）。
        static bool BuildReference(const ClusterWorkItemGenInput &in,
                                   const scene::ssbo::ClusterGeometryBaseRow *base_rows,
                                   ClusterWorkItemGenResult &result);

        //── §4.2h 帧槽流：让 cut 链在**同一次提交**里消费 GPU 生成的工作项 ────────────
        //
        // 用法（每帧一次）：
        //   Prepare(slot, in) → Query(slot, desc) → 把 desc 的两个地址交给 cut 链 push
        //   → 在调用方的命令缓冲里 Record(slot, cmd) → 调用方插屏障 → NF/闭包/cut
        //   → StreamSubmit → fence → StreamTryRetire → Readback(slot, result)
        // 屏障由**调用方**下（生成核与消费者在同一命令缓冲里，谁在中间谁负责）。
        // 命令缓冲必须来自支持单独 reset 的池且仅通过 StreamSubmit 提交一次；
        // 取消和退役会重置整个命令缓冲，原队列须活到退役完成。
        // 生产帧接入须先完成 C4。

        /// rh5-cull-history（R4）：帧槽流生产总开关，**默认关闭**。
        /// C4 生产帧接线落地前，StreamPrepare（及经它覆盖的 StreamRun）一律拒绝，
        /// 防止调用方把未接管的流路径当成已生产能力使用。
        /// 验证工程/探针需显式 `SetStreamProductionEnabled(true)` 后才可走流。
        static void SetStreamProductionEnabled(bool enabled);
        static bool IsStreamProductionEnabled();

        /// 建/扩本槽缓冲并写入输入：候选上传、计数表重置为 `[0,0,capacity,0]`、
        /// 发射表预置 `0xDEADBEEF` 哨兵（`prefill_sentinel=false` 时跳过后一项，生产口径）。
        /// 校验：候选数/容量非 0 且 ≤ `kMaxCandidates`、基址表地址与容量有效、
        /// `ceil(candidate_count/64)` ≤ 设备 `maxComputeWorkGroupCount.x`。
        bool StreamPrepare(uint32_t slot, const ClusterWorkItemGenInput &in,
                           bool prefill_sentinel = true);

        /// 取本槽地址/容量快照。未 Prepare 过返回 false 且清零。
        bool StreamQuery(uint32_t slot, ClusterWorkItemGenStreamDesc &desc) const;

        /// 只**录制**派发（不 Begin/Submit/等待），用于与 NF/闭包/cut 同命令缓冲单次提交。
        /// Begin/End 与屏障由调用方负责，提交必须通过 StreamSubmit。
        /// §83.4：cmd 为引擎 compute 命令缓冲；本槽候选表 Read / 发射表 Write /
        /// 计数表 Write 一并登记进其用途集，提交后保活到完成证据到达。
        bool StreamRecord(uint32_t slot, ::hgl::render::vulkan::CommandBuffer *cmd);

        /// Submit exactly the command buffer recorded for this slot, binding real queue evidence.
        /// §83.4：走 wrapper SubmitDetailed 绑定用途集并取 token，返回四态 ::hgl::render::vulkan::SubmitResult。
        /// Submitted 才推进到 Submitted 态；Failed/Unknown（可能已下发）冻结槽（Submitted
        /// 态但 token 无效，Cancel/Prepare/Retire 全拒），绝不按未提交回滚；NotSubmitted
        /// 保持 Recording 供调用方安全 Cancel。
        ::hgl::render::vulkan::SubmitResult StreamSubmit(uint32_t slot, ::hgl::render::vulkan::Queue &queue,
                                         ::hgl::render::vulkan::CommandBuffer *cmd,
                                         const ::hgl::render::vulkan::SemaphoreSubmit *waits, uint32_t wait_count,
                                         const ::hgl::render::vulkan::SemaphoreSubmit *signals, uint32_t signal_count);

        /// Cancel an unsubmitted recording by resetting its command buffer.
        bool StreamCancel(uint32_t slot);

        /// Retire a submitted slot only with the original live queue and its completed fence.
        bool StreamTryRetire(uint32_t slot, ::hgl::render::vulkan::Queue &queue);

        /// Recover a queue retained by StreamRun after a failed fence wait; timeout must be finite.
        bool StreamWaitOwned(uint32_t slot, uint64_t timeout_ns);

        /// 完成并退役后回读本槽。`result` 先被重置。
        bool StreamReadback(uint32_t slot, ClusterWorkItemGenResult &result);

        /// 便捷体：Prepare + 自建命令缓冲 + Submit + fence + Readback（等价于 `Run`，
        /// 但缓冲留在槽上、地址可复用）。返回的 `result` 含 emitted 整段回读。
        bool StreamRun(uint32_t slot, const ClusterWorkItemGenInput &in,
                       ClusterWorkItemGenResult &result, bool prefill_sentinel = true);

        /// 释放全部槽；存在录制中或在途槽时整体拒绝（`Shutdown` 自动调用）。
        bool StreamRelease();

        /// 设备允许的单派 x 维上限（取不到时返回 0 ⇒ 调用方按「未知」处理，不放松断言）
        uint32_t MaxDispatchX() const;

        //── 容量界（§4.2h）：三个乘积一律 uint64 累乘后判回绕，禁止 32 位先溢再截 ──
        //
        // 口径真源是设计文档 §9：leaf（簇）数**不是**已证上界 —— 一个 work item 的
        // 选中行数上界是它自己的 `cluster_count`（闭包只会补真、不会补假），所以
        // 整批上界 = 活行数 × max(cluster_count)。而活行数在 GPU 生成链里宿主只知道
        // 容量上界 = candidate_count ⇒ 表必须按容量建，不能按 count 建。
        //
        /// selected 表最坏情形行数 = work_item_capacity × max_cluster_count
        static bool WorstCaseSelectedCapacity(uint32_t work_item_capacity,
                                              uint32_t max_cluster_count,
                                              uint64_t &out);
        /// NF 表最坏情形字数 = work_item_capacity × max_group_count（`nf_stride` = max_group_count）
        static bool WorstCaseNfWords(uint32_t work_item_capacity,
                                     uint32_t max_group_count,
                                     uint64_t &out);

    private:
        struct PendingRun
        {
            ::hgl::render::vulkan::Queue *queue = nullptr;
            ::hgl::render::vulkan::Buffer *candidate = nullptr;
            ::hgl::render::vulkan::Buffer *emitted = nullptr;
            ::hgl::render::vulkan::Buffer *count = nullptr;
            BufferHandle candidate_handle;
            BufferHandle emitted_handle;
            BufferHandle count_handle;
            // §83.4：引擎 compute 命令缓冲（自带用途集）。等待失败时由本结构持有所有权，
            // 直到 RunWaitPending 证明完成并 reset 后才释放，绝不在飞销毁。
            ::hgl::render::vulkan::CommandBuffer *cmd = nullptr;
        };

        /// 一个帧槽的常驻缓冲（宿主指针，本类持有所有权；分配量只增不减）
        struct StreamSlot
        {
            enum class State : uint8_t { Idle, Prepared, Recording, Submitted, Complete };
            ::hgl::render::vulkan::Buffer *candidate = nullptr;
            ::hgl::render::vulkan::Buffer *emitted = nullptr;
            ::hgl::render::vulkan::Buffer *count = nullptr;
            BufferHandle candidate_handle;
            BufferHandle emitted_handle;
            BufferHandle count_handle;
            uint32_t candidate_rows = 0;    ///< 候选表已分配行数
            uint32_t emitted_rows = 0;      ///< 发射表已分配行数
            uint32_t candidate_count = 0;   ///< 本批候选行数（≤ candidate_rows）
            uint32_t capacity = 0;          ///< 本批发射容量（≤ emitted_rows）
            uint64_t addr_geom_base = 0;    ///< 本批基址表基址（录制派发时要用）
            uint32_t geom_base_capacity = 0;
            bool prepared = false;
            State state = State::Idle;
            // §83.4：本槽当前录制到的引擎 compute 命令缓冲（非 owning，外部 CB 也走这里）。
            ::hgl::render::vulkan::CommandBuffer *recorded_cmd = nullptr;
            // StreamRun 自建 CB 的所有权落点：等待失败保留路径与成功后都由槽持有，
            // ReleaseSlot / StreamWaitOwned 负责释放；外部（example）CB 此字段恒空。
            ::hgl::render::vulkan::CommandBuffer *owned_cmd = nullptr;
            /// C4-A：提交瞬间生成的不可变凭据；退役只认它，不再重新采样队列状态。
            ::hgl::render::vulkan::GpuSubmissionToken token;
            ::hgl::render::vulkan::Queue *owned_queue = nullptr;
        };

        bool PrepareSlot(StreamSlot &s, const ClusterWorkItemGenInput &in, bool prefill_sentinel);
        void ReleaseSlot(StreamSlot &s);

        /// §4.2h：单派 x 维边界检查。`limit` 取不到（0）时**按不通过处理**——
        /// 宁可拒绝提交，也不能派一个可能被设备静默截断的 dispatch。
        static bool CheckDispatchBound(::hgl::render::vulkan::Device *device, uint32_t group_count_x,
                                       const char *&why);

    private:
        scene::GraphicsContext *context_ = nullptr;
        scene::BufferManager *buffer_manager_ = nullptr;
        ::hgl::render::vulkan::ComputePipeline *pipeline_ = nullptr;   ///< cluster_work_item_gen.comp

        /// 本体身份（建管线时取得）：派发前据此登记 Read 用途。
        PipelineHandle pipeline_handle_;
        PendingRun pending_run_;
        StreamSlot streams_[kStreamSlots];
    };
}//namespace hgl::ecs
