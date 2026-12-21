#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/CoreType.h>
#include <hgl/render/contracts/BufferAnnotation.h>        // HGL_SSBO_ROW（BufferGen 整结构注解）
#include <hgl/common/RenderOptions.h>          // §1b ULRE_MAX_VISIBLE_ENTITIES（容量单源）
#include <hgl/shader/contract/GpuCullContract.h> // ArenaPassCount（pass 数单源）
#include <cstddef>
#include <cstdint>

namespace hgl::scene
{
    /**
     * GPU 模型展开竞技场（**世界私有**，地址经 WorldAddresses.addr_model_expansion 下发；
     * GLSL：#define model_expansion_arena ModelExpansionArenaRef(world_addresses.addr_model_expansion).arena）。
     *
     * 为什么扩展地址放在此表而不是 push constants：剔除 push block 必须守住 Vulkan
     * 128 B 最小保证；相位/输出流字段加入后当前为 120 B。该表**按帧槽切份**，天然随帧滚动，
     * 并且后续历史/LOD/实例数据只需追加列，无需再扩大管线布局。
     *
     * ## 部件 → 素材桶：为什么是 per-实体表而不是 per-部件表
     *
     * 展开侧每个部件都要落到"该部件几何所在的素材桶"里，而桶号是 **CPU 批装配期的块内
     * 编号**（着色器无从推导）。最初设计过 `uint32_t[部件池行号] → 相对槽位` 的 per-部件表，
     * 但它**不成立**：桶号是 (批, pass) 局部的，同一模板出现在两个批（或两个 pass）里时
     * 同一行会需要两个不同值 —— 一张表装不下（后写覆盖前写 = 画错几何）。
     *
     * 最终口径：相对基点从"实体标签"换成**模板素材桶组基址**，并让基址本身成为 per-实体数据
     *（本表的 `bucket_base_addr`）：
     * - CPU 装批时按 (批, 模板) 分配一段连续桶 = 该模板的**素材桶组**（组内第 i 个桶 =
     *   模板内 `bucket_slot == i` 的部件几何），并把组基址写给批内**每个**模板实体；
     * - 部件行自带的 `ModelPartRow.bucket_slot` 是**模板内常量**（按部件几何首次出现去重），
     *   与批 / pass / 帧全无关 ⇒ 不需要 per-部件表，也不需要每帧清理；
     * - 展开侧 `桶号 = bucket_base[blk][实体] + part.bucket_slot`。
     *
     * 于是同一模板跨批、跨 pass、跨帧都得到正确桶号，且同模板多实例共享同一组桶
     *（= 实例化前提：`groupCountY` 累加）。`kModelExpansionInvalidBucketBase` = 本帧没给
     * 该实体分配组（模板未打包 / 该批不接管）⇒ 展开侧整体跳过该实体。
     *
     * 语义（T3.1）：模板实体的**根变换**已在实体行里（`row[Transform]` → L2W 行号），
     * 部件世界矩阵 = 根世界矩阵 × `ModelPartRow.local_matrix`，无法用"行号"表达 ⇒ 展开侧
     * 把合成矩阵写进 L2W 池的**展开段**（紧跟动态段之后，每帧槽一份），实例行的
     * `l2w_out` 就指向段内行号。段内行号与剔除实例行号**一一对应**（`l2w_base_row + inst_row`）
     * ⇒ 无需第二张映射表。
     *
     * `flags` 位定义见 `ModelExpansionFlag`：展开/剔除旁路/诊断模式与阶段编码；
     * bit 8 仅在 Part 诊断请求期间启用有界 GPU 判定记录。
     */
    struct alignas(16) HGL_SSBO_ROW ModelExpansionArena
    {
        uint32_t flags = 0;                     ///< 展开、剔除旁路与分阶段诊断控制位
        uint32_t l2w_base_row = 0;              ///< 本帧槽展开矩阵段起始行号（L2W 池绝对行）
        uint32_t l2w_row_capacity = 0;          ///< 段行数；`inst_row >= capacity` ⇒ 该实例不写（防越界）
        uint32_t bucket_base_count = 0;         ///< 桶组基址表行数（= kModelExpansionMaxBucketBaseRows）

        uint64_t bucket_base_addr = 0;          ///< 桶组基址表（u32 一行，下标 = blk*每pass容量 + 实体下标）
        uint64_t prev_l2w_base_row = 0;         ///< 上一帧展开矩阵段起始行号（L2W 池绝对行，TAA motion vector 用）
        uint64_t custom_data_addr = 0;          ///< 实例自定义数据表基址（`InstanceCustomData`，16 B/行，
                                                ///<   行号 = 剔除实例行号 `inst_row`，容量同 `l2w_row_capacity`）；
                                                ///<   0 = 未启用 ⇒ 展开侧不写本表
        uint64_t group_bucket_base_addr = 0;    ///< 二级组路由表（uvec4 一行）：下标 =
                                                ///<   `pass * kModelExpansionGroupBucketSlotsPerPass + 组表偏移`，
                                                ///<   值 = (桶基址, 有效材质ID, 有效纹理ID, 材质有效位)；
                                                ///<   0 = 未启用 ⇒ 展开侧退回一级表 `bucket_base_addr`（单组兼容）
        uint64_t part_history_read_addr = 0;    ///< 部件历史可见性读表（GPU 常驻双缓冲）。
        uint64_t part_history_write_addr = 0;   ///< 部件历史可见性写表（当前帧）。
        uint64_t late_meshlet_work_items_addr = 0; ///< MainLate 独立 MeshletWorkItem 流。
        uint64_t late_meshlet_work_item_count_addr = 0; ///< MainLate 工作项计数槽。
        uint32_t late_l2w_base_row = 0;         ///< MainLate 实例行对应的 L2W 展开段起点。
        uint32_t history_flags = 0;             ///< 历史表有效性与布局标志。
        uint32_t late_instance_sector_offset = 0; ///< MainLate 相对 Early/Shadow 实例行区的起点。
        uint32_t shadow_l2w_base_row = 0;       ///< Shadow 独立展开矩阵段起点。
        uint64_t cluster_lod_early_addr = 0;   ///< Compact Cluster IDs, main early frame slot.
        uint64_t cluster_lod_late_addr = 0;    ///< Independent main late selection.
        uint64_t batch_entity_desc_addr = 0;   ///< CPU-staged per-entity batch descriptor table (BDA).
        uint64_t batch_matrix_addr = 0;        ///< CPU-staged per-instance L2W matrix array (BDA).
        uint32_t batch_matrix_capacity = 0;    ///< Number of mat4 rows at batch_matrix_addr.
        uint32_t batch_padding = 0;
    };

    /// Per-entity model instance batch descriptor consumed by GPU template expansion.
    /// External GPU-authoritative matrices use matrix_addr/custom_addr directly;
    /// CPU-authoritative batches use arena-relative row offsets.
    struct alignas(16) ModelBatchEntityDesc
    {
        uint64_t matrix_addr = 0;
        uint32_t matrix_offset = 0;
        uint32_t matrix_count = 0;
        uint64_t custom_addr = 0;
        uint32_t custom_offset = 0;
        uint32_t flags = 0;
    };

    inline constexpr uint32_t kModelExpansionBatchMatrixCapacity = 65536u;
    inline constexpr uint32_t kModelBatchDescFlagPresent = 1u << 0;  ///< This entity slot is an instance batch (including empty).
    inline constexpr uint32_t kModelBatchDescFlagExternal = 1u << 1; ///< Matrices/custom colors are read from external BDAs.
    inline constexpr uint32_t kModelBatchDescFlagHasExtension = 1u << 2; ///< An extension row is present at the same entity index.
    inline constexpr uint32_t kModelBatchExtensionVersionMask = 0xFFFFu;
    inline constexpr uint32_t kModelBatchExtensionVersion = 1u;
    inline constexpr uint32_t kModelBatchExtensionFlagValid = 1u << 16;
    /// Independent graphics-consumable qualification for the same submission
    /// version. Only published after material/pipeline/texture/row/command
    /// preparation succeeds; expansion never infers takeover from Valid alone.
    inline constexpr uint32_t kModelBatchExtensionFlagDrawable = 1u << 17;

    /// Tail table row: only consumed when kModelBatchDescFlagHasExtension is set.
    /// `reserved` stores decision_offset in the low 32 bits and the nonzero
    /// submission version stamp in the high 32 bits.
    struct alignas(16) ModelBatchExtensionDesc
    {
        uint64_t decision_addr = 0u;
        uint32_t max_rows = 0u;
        uint32_t version_flags = 0u;
        uint64_t reserved = 0u;

        uint32_t GetDecisionOffset() const { return static_cast<uint32_t>(reserved); }
        uint32_t GetSubmissionVersion() const { return static_cast<uint32_t>(reserved >> 32u); }
        void SetQualification(uint32_t decision_offset, uint32_t submission_version)
        {
            reserved = static_cast<uint64_t>(decision_offset)
                     | (static_cast<uint64_t>(submission_version) << 32u);
        }
    };

    static_assert(sizeof(ModelBatchEntityDesc) == 32, "ModelBatchEntityDesc must be 32 bytes");
    static_assert(sizeof(ModelBatchExtensionDesc) == 32 && alignof(ModelBatchExtensionDesc) == 16,
                  "ModelBatchExtensionDesc must be 16B aligned and 32 bytes");

    inline constexpr uint32_t kModelBatchDecisionLayoutVersion = 1u;
    enum class ModelBatchDecisionState : uint32_t
    {
        Model = 0u,
        Crossfade = 1u,
        Impostor = 2u,
        Hidden = 3u,
        Rejected = 4u,
    };
    struct alignas(16) ModelBatchDecision
    {
        uint32_t state = static_cast<uint32_t>(ModelBatchDecisionState::Model);
        uint32_t reason = 0u;
        uint32_t primary_layer = 0u;
        uint32_t flags = 0u;
        float screen_ratio = 0.0f;
        uint32_t weight_q9 = 511u;
        uint32_t history_state = 0u; ///< low 2 bits history state, high 30 bits submission version
        uint32_t reserved = 0u;
    };
    static_assert(sizeof(ModelBatchDecision) == 32 && alignof(ModelBatchDecision) == 16,
                  "ModelBatchDecision must be 16B aligned and 32 bytes");
    inline constexpr uint32_t kModelBatchDecisionHistoryStateMask = 0x3u;
    inline constexpr uint32_t kModelBatchDecisionVersionShift = 2u;
    inline constexpr uint32_t kModelBatchDecisionVersionMask = 0x3FFFFFFFu;

    /// F1: per-instance observation intent, independent from color visibility.
    enum class ModelBatchObservationIntent : uint32_t
    {
        Invalid = 0u,
        Model = 1u,
        Transition = 2u,
        Far = 3u,
    };
    inline constexpr uint32_t kModelBatchObservationFlagValid = 1u << 0u;
    inline constexpr uint32_t kModelBatchObservationFlagVisible = 1u << 1u;
    struct alignas(16) ModelBatchObservationRecord
    {
        uint32_t intent = static_cast<uint32_t>(ModelBatchObservationIntent::Invalid);
        uint32_t weight_q9 = 511u;
        uint32_t flags = 0u;
        uint32_t reason = 0u;
    };
    static_assert(sizeof(ModelBatchObservationRecord) == 16 && alignof(ModelBatchObservationRecord) == 16,
                  "ModelBatchObservationRecord must be 16B aligned and 16 bytes");

    /// Per-pass GPU model-batch output capacities. All regions are sized from
    /// these constants at device-buffer creation time; the CPU planner uses
    /// the same limits so a reservation can never address beyond a region.
    inline constexpr uint32_t kModelBatchGpuDecisionCapacity = ULRE_MAX_VISIBLE_ENTITIES;
    inline constexpr uint32_t kModelBatchGpuProxyRowCapacity = ULRE_MAX_VISIBLE_ENTITIES;
    inline constexpr uint32_t kModelBatchGpuMaxSegments = 4096u;
    inline constexpr uint32_t kModelBatchGpuMaxClassifyBatches = 1024u;
    inline constexpr uint32_t kModelBatchGpuCountersPerRequest = 2u; // compact count + overflow count
    inline constexpr uint32_t kModelBatchGpuCounterCount =
        kModelBatchGpuMaxClassifyBatches * kModelBatchGpuCountersPerRequest;
    /// Proxy rows are billboard quads (6 vertices, <=192 per workgroup) => 1 mesh group.
    inline constexpr uint32_t kModelBatchProxyMeshGroupsX = 1u;
    inline constexpr uint32_t kModelBatchReasonProxyRowFailed = 8u;
    /// ModelBatchDecision.flags carries the ideal (ready-independent) blend set.
    inline constexpr uint32_t kModelBatchDecisionIdeaLayer1Shift = 0u;
    inline constexpr uint32_t kModelBatchDecisionIdeaLayer2Shift = 11u;
    inline constexpr uint32_t kModelBatchDecisionIdealCountShift = 22u;
    inline constexpr uint32_t kModelBatchDecisionIdeaLayerMask = 0x7FFu;
    inline constexpr uint32_t kModelBatchDecisionIdealCountMask = 3u;

    /// Classify params.flags: bounds are missing/untrusted, keep the model
    /// representation without inventing a bounding box.
    inline constexpr uint32_t kModelBatchClassifyFlagBoundsMissing = 1u;
    /// Classify params.flags: enable bidirectional dither crossfade in the
    /// transition band; without it enter/exit hysteresis selects pure states.
    inline constexpr uint32_t kModelBatchClassifyFlagCrossfade = 2u;
    /// Classify params.flags: allow nearest-ready approximation for a missing
    /// target layer within the layout header's max_angle_deg.
    inline constexpr uint32_t kModelBatchClassifyFlagNearestReady = 4u;

    /// GPU selection layout header: direction-domain spec plus policy limits.
    struct alignas(16) ModelBatchLayoutHeader
    {
        uint32_t distribution = 0u;
        uint32_t azimuth_count = 0u;
        uint32_t elevation_count = 0u;
        uint32_t flags = 0u;
        float base_elevation_deg = 0.0f;
        float min_elevation_deg = 0.0f;
        float max_elevation_deg = 0.0f;
        float max_angle_deg = 35.0f;
        float alpha_cutoff = 0.5f;
        uint32_t reserved[3] = {};
    };
    static_assert(sizeof(ModelBatchLayoutHeader) == 48u, "ModelBatchLayoutHeader must be 48 bytes");

    /// Per-layer framing/basis metadata (80 B, matches ImpostorViewMeta in GLSL).
    struct alignas(16) ModelBatchViewMeta
    {
        float right[4] = {};
        float up[4] = {};
        float direction[4] = {};
        float center_half[4] = {};
        float depth_range[4] = {};
    };
    static_assert(sizeof(ModelBatchViewMeta) == 80u, "ModelBatchViewMeta must be 80 bytes");

    /// Persistent GPU LOD history per decision slot (16 B). history_key binds
    /// entity, view identity, topology, binding/layout and bounds; mismatches
    /// cold-start from Model instead of inheriting stale hysteresis.
    struct alignas(16) ModelBatchHistoryEntry
    {
        uint32_t state = 0u;
        uint32_t reserved = 0u;
        uint64_t history_key = 0u;
    };
    static_assert(sizeof(ModelBatchHistoryEntry) == 16 &&
                  alignof(ModelBatchHistoryEntry) == 16,
                  "ModelBatchHistoryEntry ABI must be 16 bytes");

    struct alignas(16) ModelBatchClassifyParams
    {
        uint64_t matrix_addr = 0u;
        uint64_t history_addr = 0u;
        uint64_t decision_addr = 0u;
        uint64_t row_addr = 0u;
        uint64_t command_addr = 0u;
        uint64_t counter_addr = 0u;
        uint64_t ready_bitmap_addr = 0u;
        uint64_t view_meta_addr = 0u;
        float view_projection[16] = {};
        float bounds_min[4] = {};
        float bounds_max[4] = {};
        float anchor[4] = {};
        uint32_t instance_count = 0u;
        uint32_t state_capacity = 0u;
        uint32_t layout_view_count = 0u;
        uint32_t flags = 0u;
        float enter_ratio = 0.1f;
        float exit_ratio = 0.14f;
        float viewport_width = 0.0f;
        float viewport_height = 0.0f;
        uint32_t layout_version = kModelBatchDecisionLayoutVersion;
        float nearest_ready_max_angle_deg = 35.0f;
        uint64_t topology_generation = 0u;
        uint64_t view_identity = 0u;
        uint64_t history_key = 0u;
        /// D4 reservation: compact proxy row capacity and indirect segment range.
        uint32_t row_capacity = 0u;
        uint32_t segment_offset = 0u;
        uint32_t segment_count = 0u;
        uint32_t rows_per_segment = 0u;
        uint32_t command_groups_x = kModelBatchProxyMeshGroupsX;
        uint32_t reserved1 = 0u;
        uint64_t history_write_addr = 0u;
        /// Explicit observer input for classification: never reverse a combined VP.
        float view_position[4] = {};
        float view_forward[4] = {};
        uint32_t view_projection_type = 0u; ///< 0 perspective, 1 orthographic
        uint32_t submission_version = 0u;   ///< nonzero stamp matching drawable qualification
        /// F1 sidecar observation records for this batch's reserved range.
        uint64_t observation_addr = 0u;
    };
    static_assert(sizeof(ModelBatchClassifyParams) == 320 && alignof(ModelBatchClassifyParams) == 16,
                  "ModelBatchClassifyParams ABI must remain 16B aligned and 320 bytes");
    static_assert(offsetof(ModelBatchClassifyParams, history_key) == 232u);
    static_assert(offsetof(ModelBatchClassifyParams, history_write_addr) == 264u);
    static_assert(offsetof(ModelBatchClassifyParams, view_position) == 272u);
    static_assert(offsetof(ModelBatchClassifyParams, view_forward) == 288u);
    static_assert(offsetof(ModelBatchClassifyParams, view_projection_type) == 304u);
    static_assert(offsetof(ModelBatchClassifyParams, submission_version) == 308u);
    static_assert(offsetof(ModelBatchClassifyParams, observation_addr) == 312u);
    static_assert(sizeof(ModelExpansionArena) == 144, "ModelExpansionArena must be 144 bytes");
    static_assert(offsetof(ModelExpansionArena, cluster_lod_early_addr) == 96);
    static_assert(offsetof(ModelExpansionArena, cluster_lod_late_addr) == 104);
    static_assert(offsetof(ModelExpansionArena, batch_entity_desc_addr) == 112);
    static_assert(offsetof(ModelExpansionArena, batch_matrix_addr) == 120);
    static_assert(offsetof(ModelExpansionArena, batch_matrix_capacity) == 128);
    static_assert(offsetof(ModelExpansionArena, part_history_read_addr) == 48);
    static_assert(offsetof(ModelExpansionArena, part_history_write_addr) == 56);
    static_assert(offsetof(ModelExpansionArena, late_meshlet_work_items_addr) == 64);
    static_assert(offsetof(ModelExpansionArena, late_meshlet_work_item_count_addr) == 72);
    static_assert(offsetof(ModelExpansionArena, late_l2w_base_row) == 80);
    static_assert(offsetof(ModelExpansionArena, history_flags) == 84);
    static_assert(offsetof(ModelExpansionArena, late_instance_sector_offset) == 88);
    static_assert(offsetof(ModelExpansionArena, shadow_l2w_base_row) == 92);

    /// 展开启用位（`flags`）
    inline constexpr uint32_t kModelExpansionFlagEnabled =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::Enabled);
    inline constexpr uint32_t kModelExpansionFlagCullBypass =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::CullBypass);
    inline constexpr uint32_t kModelExpansionFlagDiagnosticCumulative =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::DiagnosticCumulative);
    inline constexpr uint32_t kModelExpansionFlagDiagnosticIsolated =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::DiagnosticIsolated);
    inline constexpr uint32_t kModelExpansionFlagDiagnosticRecords =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::DiagnosticRecords);
    inline constexpr uint32_t kModelExpansionFlagFaultWrongZComparison =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::FaultWrongZComparison);
    inline constexpr uint32_t kModelExpansionFlagFaultShrinkBounds =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::FaultShrinkBounds);
    inline constexpr uint32_t kModelExpansionFlagFaultReverseCone =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::FaultReverseCone);
    inline constexpr uint32_t kModelExpansionFlagFaultForceHZBMiss =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::FaultForceHZBMiss);
    inline constexpr uint32_t kModelExpansionFlagFaultForceMip0 =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::FaultForceMip0);
    inline constexpr uint32_t kModelExpansionFlagFaultWrongIdentity =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::FaultWrongIdentity);
    inline constexpr uint32_t kModelExpansionFlagFaultWrongWorldTransform =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::FaultWrongWorldTransform);
    inline constexpr uint32_t kModelExpansionHistoryFlagValid =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionHistoryFlag::Valid);
    inline constexpr uint32_t kModelExpansionDiagnosticStageShift =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::DiagnosticStageShift);
    inline constexpr uint32_t kModelExpansionDiagnosticStageMask =
        static_cast<uint32_t>(hgl::shader::contract::ModelExpansionFlag::DiagnosticStageMask);

    /// 槽头字节数（表体从「槽基址 + 本值」开始；与 GPUCullSystem::kExpansionHeaderBytes 同值）
    inline constexpr uint32_t kModelExpansionHeaderBytes =
        static_cast<uint32_t>((sizeof(ModelExpansionArena) + 15u) / 16u * 16u);

    /// 单个 pass 的桶组基址表容量（**单源**：`RenderOptions.h` §1b
    /// `ULRE_MAX_VISIBLE_ENTITIES`；与 GPUCullSystem::kArenaRowsPerPass 同值，
    /// 由 GPUCullSystem 的 static_assert 锁死）
    inline constexpr uint32_t kModelExpansionBucketBaseRowsPerPass = ULRE_MAX_VISIBLE_ENTITIES;

    /// 桶组基址表总行数上限（pass 数 × 单 pass 容量；pass 数取契约真源
    /// `ArenaPassCount::Passes`，与 `GPUCullSystem::kArenaRows` 的对拍 assert 锁死）
    inline constexpr uint32_t kModelExpansionMaxBucketBaseRows =
        static_cast<uint32_t>(hgl::shader::contract::ArenaPassCount::Passes)
        * kModelExpansionBucketBaseRowsPerPass;
    inline constexpr uint32_t kModelExpansionBatchDescCount = kModelExpansionMaxBucketBaseRows;

    /// Shader derives the extension table address from batch_entity_desc_addr.
    /// Keep this ABI distance in sync with MODEL_BATCH_EXTENSION_TABLE_OFFSET_FROM_DESC.
    inline constexpr uint64_t kModelBatchExtensionTableOffsetFromDesc =
        static_cast<uint64_t>(kModelExpansionBatchDescCount) * 32u
        + static_cast<uint64_t>(kModelExpansionBatchMatrixCapacity) * (64u + 16u);
    static_assert(kModelBatchExtensionTableOffsetFromDesc == 7864320u,
                  "extension table distance ABI changed; update GLSL constant");

    /// 实体未分配模板素材桶组时的哨兵值（表初值 / CPU 允许显式写入）
    inline constexpr uint32_t kModelExpansionInvalidBucketBase = 0xFFFFFFFFu;

    /// 单 pass 的二级组路由表容量（uvec4 槽数）。
    ///
    /// 容量口径 = CPU 装批期每帧按 (pass, 模板, 有效绑定) 分配组槽，与可见实体数
    /// 无关（组数由"本 pass 有多少个模板、各自几个 shading_group"决定）⇒ 固定常量即可，
    /// 4096 槽 = 64 KB/pass。CPU 侧越界 = 装配 bug，一律 fail-fast（整批不接管），
    /// 不做静默截断。
    inline constexpr uint32_t kModelExpansionGroupBucketSlotsPerPass = 4096;

    /// 二级组基址表总槽数（pass 数 × 单 pass 容量）
    inline constexpr uint32_t kModelExpansionMaxGroupBucketSlots =
        static_cast<uint32_t>(hgl::shader::contract::ArenaPassCount::Passes)
        * kModelExpansionGroupBucketSlotsPerPass;
}
