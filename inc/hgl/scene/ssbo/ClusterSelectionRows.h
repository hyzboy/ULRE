#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/contracts/BufferAnnotation.h>
#include <cstddef>
#include <cstdint>

/**
* 阶段 C2：cut 的两级压紧输出（Selected / Visible）与选择队列头的**冻结 ABI**。
* 见 doc/meshlet-lod-build-contract.md §4.3。
*
* 数据流（每个视图 × 每个输出流各一套独立缓冲，见 plan §9.1）：
*   ClusterWorkItem（实例 × part，指向 ClusterMetaPool 的一段）
*     → cut 判定 → **Selected**（本视图选中的 cluster，可跨多个 depth，顺序无意义）
*       → pass 可见性测试 → **Visible**（压紧后的绘制集，顺序仍无意义，由 ID 定序保证可比）
*
* 三条硬约定：
*   1. 每行都带 `instance_row` + `part_row`（来源）与 `cluster_index`（稳定 cluster ID，
*      = ClusterMetaPool 行内的局部 ID）+ `descriptor_row`（**绝对** ClusterDescriptorPool 行）。
*      显式给两个 ID 是为了让「谁被选中」可以按 ID 判等，而不依赖任何追加顺序（contract §6.18）。
*   2. `descriptor_row == work_item.descriptor_first + cluster_index` 是唯一合法映射，
*      C3 的参考 cut 与 oracle 对拍断言它（`CheckSelectedRowMapping`）。
*   3. 追加只能经 `AppendClusterSelected` / `AppendClusterVisible`（原子序位 + 满即置 overflow，
*      绝不部分写入）。溢出时整批结果作废，不得提交半幅图（plan §9.1）。
*/
namespace hgl::scene::ssbo
{
    /// 选中项 / 可见项（16 字节，四个字段前向一致：Visible 只是 Selected 的子集流）。
    struct alignas(16) HGL_SSBO_ROW ClusterSelectedRow
    {
        uint32_t instance_row = 0;    ///< 剔除实例行（0 = 无实例的独立几何）
        uint32_t part_row = 0;        ///< 模型部件行（0 = 独立几何）
        uint32_t cluster_index = 0;   ///< 稳定 cluster ID（局部于本 part 的 cluster 段）
        uint32_t descriptor_row = 0;  ///< 绝对 ClusterDescriptorPool 行 = descriptor_first + cluster_index
    };

    /// 可见项：布局与 Selected 相同（同样 4 字段），单独命名以便阶段 D 追加 pass 相关列。
    struct alignas(16) HGL_SSBO_ROW ClusterVisibleRow
    {
        uint32_t instance_row = 0;
        uint32_t part_row = 0;
        uint32_t cluster_index = 0;
        uint32_t descriptor_row = 0;
    };

    static_assert(sizeof(ClusterSelectedRow) == 16);
    static_assert(alignof(ClusterSelectedRow) == 16);
    static_assert(offsetof(ClusterSelectedRow, part_row) == 4);
    static_assert(offsetof(ClusterSelectedRow, cluster_index) == 8);
    static_assert(offsetof(ClusterSelectedRow, descriptor_row) == 12);

    static_assert(sizeof(ClusterVisibleRow) == 16);
    static_assert(offsetof(ClusterVisibleRow, cluster_index) == 8);
    static_assert(offsetof(ClusterVisibleRow, descriptor_row) == 12);

    /// 选择队列头（32 字节）：计数、溢出与完成状态。每 (世界, 帧槽, 视图, 输出流) 一份。
    /// GPU 侧只用 atomicAdd 追加计数；`stage` 由 CPU 在派发前/回读后写入。
    struct alignas(16) HGL_SSBO_ROW ClusterSelectionHeader
    {
        uint32_t selected_count = 0;   ///< Selected 表已追加行数（原子追加）
        uint32_t visible_count = 0;    ///< Visible 表已追加行数（原子追加）
        uint32_t work_item_count = 0;  ///< 本视图参与的 ClusterWorkItem 行数
        uint32_t overflow_flags = 0;   ///< kClusterOverflow* 位；非 0 ⇒ 整批作废
        uint32_t stage = 0;            ///< kClusterStage*：单调推进，回读时用来判断是否收敛
        uint32_t reserved0 = 0;        ///< 必须为 0
        uint32_t reserved1 = 0;        ///< 必须为 0
        uint32_t reserved2 = 0;        ///< 必须为 0
    };

    static_assert(sizeof(ClusterSelectionHeader) == 32);
    static_assert(alignof(ClusterSelectionHeader) == 16);
    static_assert(offsetof(ClusterSelectionHeader, visible_count) == 4);
    static_assert(offsetof(ClusterSelectionHeader, work_item_count) == 8);
    static_assert(offsetof(ClusterSelectionHeader, overflow_flags) == 12);
    static_assert(offsetof(ClusterSelectionHeader, stage) == 16);
    static_assert(offsetof(ClusterSelectionHeader, reserved0) == 20);

    /// overflow_flags 位
    inline constexpr uint32_t kClusterOverflowSelected = 1u << 0;
    inline constexpr uint32_t kClusterOverflowVisible = 1u << 1;
    inline constexpr uint32_t kClusterOverflowWorkItem = 1u << 2;

    /// 完成状态（单调：Idle < CutDone < VisibleDone < Ready）
    inline constexpr uint32_t kClusterStageIdle = 0u;
    inline constexpr uint32_t kClusterStageCutDone = 1u;
    inline constexpr uint32_t kClusterStageVisibleDone = 2u;
    inline constexpr uint32_t kClusterStageReady = 3u;

    inline constexpr uint32_t kClusterStageCount = 4u;
}//namespace hgl::scene::ssbo
