#pragma once

#include <hgl/graph/ssbo/ClusterRows.h>
#include <hgl/graph/ssbo/ClusterWorkItem.h>
#include <hgl/type/ValueArray.h>

#include <cstdint>

namespace hgl::graph
{
    class GraphicsContext;
    class ComputePipeline;
}//namespace hgl::graph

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
* `GPUCullSystem`。可写缓冲是**每次调用私有**的，派发完即销毁 ⇒ 天然满足
* 「可写状态不得跨世界/跨在飞帧复用」；真机接入时由调用方给出 per-frame-slot 的
* 候选与发射流（§4.2g 末段），本类只保证单次调用内不共享可写区。
*/
namespace hgl::ecs
{
    /// 一次生成的输入（全部是宿主内存；本类不持有所有权）
    struct ClusterWorkItemGenInput
    {
        const graph::ssbo::ClusterWorkItem *candidates = nullptr;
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
        hgl::ValueArray<graph::ssbo::ClusterWorkItem> emitted;
    };

    class ClusterWorkItemGen
    {
    public:
        /// 单批候选上限（示例/C 阶段规模足够；真机接入按 frame-slot 容量重定）
        static constexpr uint32_t kMaxCandidates = 4096u;

        ClusterWorkItemGen() = default;
        ~ClusterWorkItemGen();

        ClusterWorkItemGen(const ClusterWorkItemGen &) = delete;
        ClusterWorkItemGen &operator=(const ClusterWorkItemGen &) = delete;

        /// 现编 `module/cluster/cluster_work_item_gen.comp` 建管线（48B push）。
        bool Init(graph::GraphicsContext *context);
        void Shutdown();

        bool IsReady() const { return pipeline_ != nullptr; }

        /// 跑一次生成派发并回读。`result` 先被重置。
        bool Run(const ClusterWorkItemGenInput &in, ClusterWorkItemGenResult &result);

        /// CPU 侧同规则生成（与 `cluster_work_item_gen.comp` 一一对应），用于对拍。
        /// `base_rows` 是基址表的宿主镜像（`ActiveRowPool::RowCPU` 那一侧），
        /// 与 GPU 读到的是同一份已上传数据 ⇒ 两侧只差求值顺序，不差数据。
        /// 只填 `count/overflow/rejected/emitted`（capacity 与 candidate_count 由调用方给定）。
        static bool BuildReference(const ClusterWorkItemGenInput &in,
                                   const graph::ssbo::ClusterGeometryBaseRow *base_rows,
                                   ClusterWorkItemGenResult &result);

    private:
        graph::GraphicsContext *context_ = nullptr;
        graph::ComputePipeline *pipeline_ = nullptr;   ///< cluster_work_item_gen.comp
    };
}//namespace hgl::ecs
