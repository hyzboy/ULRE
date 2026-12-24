#pragma once

#include<hgl/mtl/MtlIncludes.h>
#include<hgl/mtl/ShaderBufferSources.h>

#include <hgl/render/planning/RenderPassSlot.h>   // 跨模块单源：pass 槽位/遍数（T4c3a）
#include <hgl/ecs/core/system/System.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/render/vulkan/Queue.h>
#include <hgl/render/vulkan/CommandBuffer.h>
#include <hgl/render/vulkan/buffer/Buffer.h>
#include <hgl/render/vulkan/buffer/IndirectCommandBuffer.h>
#include <hgl/render/vulkan/pipeline/VKComputePipeline.h>
#include <hgl/render/vulkan/VKShaderProgram.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/cull/ModelGroupRoutingTables.h>
#include <hgl/ecs/support/cull/BatchLayoutStaging.h>
#include <hgl/ecs/support/cull/CullDiagnosticContract.h>
#include <hgl/ecs/support/cull/ModelBatchOutputPlanner.h>
#include <hgl/ecs/support/cull/HistoryVisibilityBuffer.h>
#include <hgl/ecs/support/cull/PartHistoryVisibilityBuffer.h>
#include <hgl/ecs/support/cull/ClusterLodSelection.h>
#include <hgl/scene/ubo/ModelExpansionArena.h>
#include <hgl/scene/impostor/ImpostorDemand.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include <hgl/render/contracts/DebugViewMode.h>
#include <hgl/type/ValueArray.h>
#include <hgl/ecs/support/cull/HZBDiagnosticHistoryGate.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/render/vulkan/VKSubmissionToken.h>
#include <hgl/render/vulkan/VKSyncTrace.h>

namespace hgl::scene
{
    class BufferManager;
}


namespace hgl::ecs
{
    class FramePassScheduler;

    using CullOutputStream = hgl::shader::contract::CullOutputStream;
    using CullPhaseMode = hgl::shader::contract::CullPhaseMode;

    /// Runtime reduction mode; ULRE_HZB_MODE accepts off|single|two_phase.
    enum class HZBMode : uint8_t
    {
        Off,
        Single,
        TwoPhase // Requires EarlyDepthPrepass and LateDepthPrepass scheduler stages.
    };

    /// 一次 scheduled HZB 归约属于哪一段；用作本帧构建来源的诊断位。
    enum class HZBReductionPass : uint32_t
    {
        Early  = 1u << 0,   ///< EarlyDepthPrepass 之后
        Final  = 1u << 1,   ///< LateDepthPrepass 之后
        Single = 1u << 2,   ///< 单阶段 ForwardPass 之后
    };

    /// 两阶段剔除诊断快照。仅在诊断会话（DebugBridge）中采集分流计数与世代哨兵。
    struct CullDiagnostics
    {
        bool     available                = false;
        bool     counts_available         = false;
        uint32_t early_draw_count         = 0;   ///< CullOutputStream::MainEarly
        uint32_t late_draw_count          = 0;   ///< CullOutputStream::MainLate
        uint32_t shadow_draw_count        = 0;   ///< CullOutputStream::Shadow
        uint32_t hzb_mode                 = 0;   ///< 0 Off / 1 Single / 2 TwoPhase
        bool     history_valid            = false;
        uint32_t history_read_index       = 0;
        uint32_t history_write_index      = 1;
        uint32_t zero_generation_entities = 0;

        // ── 本帧 HZB 归约来源（纯 CPU 记账；用于确认 early/final 各自执行）──
        uint32_t hzb_width                = 0;
        uint32_t hzb_height               = 0;
        uint32_t hzb_mip_count            = 0;
        bool     hzb_reversed_z           = false;
        uint32_t hzb_build_mask           = 0;   ///< HZBReductionPass 位或
        uint32_t hzb_reduce_count         = 0;   ///< 本帧成功记录的归约遍数
    };

    /**
     * GPU 剔除系统（T3d-1b）
     * 
     * 职责：
     * - 在主帧图形命令缓冲中内联 dispatch MainEarly；RenderFrameSync 更新 Shadow 流
     * - 管理剔除输出 buffer（visible_indices, indirect_commands, draw_count）
     * - 将 draw_count buffer 挂到 MaterialBatch.icb_count_buffer
     * 
     * 设计：
     * - 执行阶段：Shadow 输出在 **RenderFrameSync** 更新；主帧 MainEarly 由
     *   `FramePassScheduler` 在 ForwardPass 前内联录制，保证与本帧 graphics 使用同一条命令流。
     * - 输入：EntityGPU 表（世界私有）、L2W 矩阵池、GeometryAABB 池
     * - 输出：可见实体索引表、间接绘制命令表（VkDrawMeshTasksIndirectCommandEXT 格式）、可见计数
     */
    class GPUCullSystem : public System
    {
        public:
            /// 本系统自有的单提交切片数量；不再共享全局帧槽。
            static constexpr uint32_t kCullSubmissionSlots = 1u;

        friend struct GPUCullBatchLayoutTestAccess;

    public:
        GPUCullSystem();
        ~GPUCullSystem();

        /// 显式释放（**必须**由 `ECSContext::Shutdown` 在 GraphicsContext 仍存活时调用）：
        /// 那时设备与 ShaderProgramManager 都还在，`vkDestroyPipeline` / `vkDestroyBuffer`
        /// 才合法。AppFramework 的拆除序是「ECSContext::Shutdown → GraphicsContext::Shutdown
        /// → delete ECSContext」⇒ 拖到析构才释放会踩已销毁的模块/设备。
        /// 幂等（成员释放后置空）；析构只做兜底调用。
        void Shutdown() override;

        void Update(float delta_time) override;

        /// Record one main-view cull phase into the scheduler's active graphics command buffer.
        bool RecordInlineMainCull(::hgl::render::vulkan::RenderCmdBuffer *cmd, CullPhaseMode phase_mode);
        /// Diagnostic caller must first synchronize the submitted graphics frame.
        bool ReadClusterLodStats(uint32_t frame_slot, bool late, ClusterLodStats &stats) const
        {
            return cluster_lod_.ReadStats(frame_slot, late, stats);
        }
        bool ValidateClusterLodSelection(bool late, uint32_t &checked_items);
        /// S3：注册一个 cull compute pass（带声明）。setup 只喂影子规划器，不改变实际 barrier。
        bool AddScheduledCull(FramePassScheduler &scheduler,
                              const char *pass_name,
                              CullPhaseMode phase_mode);
        bool AddScheduledHZBReduction(FramePassScheduler &scheduler,
                                      ::hgl::render::vulkan::Texture2D *depth_tex,
                                      const char *pass_name,
                                      HZBReductionPass pass);
        bool RecordReduceToCmd(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                               ::hgl::render::vulkan::Texture2D *depth_tex);

        // 初始化：创建 compute pipeline 和输出 buffer
        bool Initialize(ECSContext* context);

        /// **接管已强制**（A6-d T2）：opt-in 面（两开关 `SetEnabled`/`SetDrawOverrideEnabled`
        /// + `enable_gather` dispatch 参数）**整体删除** ⇒ dispatch 与 gather 接管恒开。
        /// 实际是否接管某批仍由 `RenderBatchPipeline::TryApplyGPUCullOverride` 逐批 guard
        /// 判定（前提清单见该函数注释）。历史：T3f-1 形态 A 回灌随 T3g 退役（见 §8.2f）。

        /// **接管护栏的"派发已定帧"判据**（T3g）：dispatch 至少完成过 **2 帧** ⇒
        /// 实体行表 / 4-ID 表都已含就绪数据，首帧 `survivors=0` 假象不可能出现。
        /// 纯 CPU 计数（不等 GPU）。
        bool IsDispatchSettled() const { return dispatch_count_ >= 2; }


        // 获取输出 buffer（供 MaterialBatch 使用）
        ::hgl::render::vulkan::Buffer* GetVisibleIndicesBuffer() const { return visible_indices_buffer_; }
        ::hgl::render::vulkan::IndirectMeshTaskBuffer* GetIndirectCommandsBuffer() const { return indirect_commands_buffer_; }
        ::hgl::render::vulkan::Buffer* GetDrawCountBuffer() const { return draw_count_buffer_; }

        BufferHandle GetVisibleIndicesHandle() const { return visible_indices_handle_; }

        uint64_t GetVisibleIndicesAddress() const { return visible_indices_addr_; }
        uint64_t GetIndirectCommandsAddress() const { return indirect_commands_addr_; }
        uint64_t GetDrawCountAddress() const { return draw_count_addr_; }
        uint64_t GetDrawCountAddress(CullOutputStream stream) const
        { return draw_count_addr_ + static_cast<uint64_t>(stream) * sizeof(uint32_t); }

        // 形态 B（T3f-2）gather 输出四表（icb 复用上面的 indirect_commands_buffer_）
        ::hgl::render::vulkan::Buffer* GetL2WOutBuffer() const { return l2w_out_buffer_; }
        ::hgl::render::vulkan::Buffer* GetCmdsOutBuffer() const { return cmds_out_buffer_; }
        ::hgl::render::vulkan::Buffer* GetMtlOutBuffer() const { return mtl_out_buffer_; }

        // ── T3i（③ 多批）：台架/对拍用只读视图 ────────────────────────────────
        // 本帧接管批数（0 = 无接管批 ⇒ cull 只为对拍出计数）。分区在 guard 装配、
        // 本帧消费（同帧同源）；台架在 cull 之后读，两处都在本帧内。
        /// 批数（**主帧 pass** 那份）。参考实现与绘制侧读的都是主帧口径。
        uint32_t GetBatchCount() const { return batch_layout.BatchCount(0); }

        /// 本帧第 index 批的竞技场切片。越界 ⇒ false（调用方不得假定容量）。
        /// T5：参数语义 = **实例空间**（`row_base` = 该桶的实例行起点，`capacity` = 桶容量），
        /// 与台架 `counters[bucket]`（本桶幸存数）配成一对，逐桶走查仍然成立。
        bool GetBatchLayout(uint32_t pass_index, uint32_t index, uint32_t &row_base, uint32_t &capacity) const
        {
            const BatchLayoutStaging::Row *row = batch_layout.RowAt(pass_index, index);

            if (!row)
                return false;

            row_base = row->row_base;
            capacity = row->capacity;
            return true;
        }

        // ── T3i（③ 多批/混材质）：批标签 / 分区 / 每批计数 ──────────────────
        // 三者均**按帧槽分份且 CPU 只写当前份**：否则本帧直写会与上一帧仍在飞行的
        // cull 竞争（同队列提交序只覆盖"新提交批次读旧批次写"，不覆盖 CPU 直写）。
        /// 批数上限。**失败模式分层**（A6-c 拍板，口径与实现一致）：
        /// · 旧：超限**逐批软降级**（该批退回 CPU 账 + 一次性 `GLogError`）——**已删**。
        /// · 今（A6-d T4b）：**fail-fast**——超限批一次性 `GLogError` 报因且**本帧不绘制**
        ///   （容量是拍板冻结值，超限 = 项目 bug，不扩容、不静默丢批）。台架 `CV_STRESS=260`
        ///   预期：`ENGAGED 256/260` + 一次报因 + 超出批无绘制。
        ///
        /// ⚠ **T5（实例化渲染）语义变更**：本上限现在是**素材桶（geometry bucket）数**，
        /// 不再是 MaterialBatch 数 —— 每个（材质批 × 几何体）组合占一行布局。同材质批里
        /// N 种几何 ⇒ N 个桶 ⇒ N 条实例化 draw（此前是 N 个 item 拉 N 条单实例 draw）。
        /// ⇒ 上限必须覆盖"整场景的几何种类数"，故由 256 提到 1024。
        static constexpr uint32_t kMaxBatches      = BatchLayoutStaging::kMaxBatches;
        static constexpr uint32_t kInvalidBatchTag = BatchLayoutStaging::kInvalidTag;   ///< 不属任何批 ⇒ cull 跳过

        // ── 容量与按 pass 的块/扇区常量 ──────────────────────────────────────
        // ⚠ 必须声明在**成员之前**：`batch_info_staging_` 等成员数组要用它们
        //   （类内声明序 = 使用序，前向引用不成立）。
        // 单源真值：`RenderOptions.h` §1b `ULRE_MAX_VISIBLE_ENTITIES`（与
        // `EntityGPUTable::kCapacity` / 桶基址表 / 变换行预算同幅随动，别在本处改数字）。
        static constexpr uint32_t kMaxVisibleEntities = ULRE_MAX_VISIBLE_ENTITIES;

        // T4c1：竞技场按 pass 分扇区（总容量 = kArenaPasses × kMaxVisibleEntities）。
        // 两个 pass 的绘制集不同（主帧 = GPU 剔除后子集；阴影 = 全量直通，T4c2/T4c3）
        // ⇒ 各写各的扇区，互不覆盖。**实体索引空间与批标签不在此列**：标签按实体记
        // "属哪一批"，与 pass 无关 ⇒ 仍为 kMaxVisibleEntities（一槽一份）。
        // 数值与 `RenderPassSlot::Count` 同值（保留字面量：门 `B.batch-info-struct-parity`
        // 对 GLSL 的 `ULRE_ARENA_PASSES` 做整数对拍，别名会让提取失败）。
        static constexpr uint32_t kArenaPasses        = 2;
        static_assert(kArenaPasses == ModelGroupRoutingTables::kPasses,
                      "kArenaPasses 与 ModelGroupRoutingTables::kPasses 漂移（分份遍数必须单源）");
        static_assert(kArenaPasses == RenderPassSlot::Count,
                      "kArenaPasses 与 RenderPassSlot::Count 漂移（分份遍数必须单源）");
        static constexpr uint32_t kArenaRowsPerPass   = kMaxVisibleEntities;
        static constexpr uint32_t kArenaRows          = kArenaPasses * kArenaRowsPerPass;
        static constexpr uint32_t kCullOutputStreamCount =
            static_cast<uint32_t>(CullOutputStream::Count);
        static_assert(kCullOutputStreamCount == 3u,
                      "CullOutputStream count is a physical arena layout contract");
        static constexpr uint32_t kCullOutputRows =
            kCullOutputStreamCount * kMaxVisibleEntities;
        static constexpr VkDeviceSize kDrawCountBufferBytes =
            ((VkDeviceSize(kCullOutputStreamCount) * sizeof(uint32_t) + 15u) / 16u) * 16u;
        static constexpr uint32_t kLateInstanceSectorOffset =
            static_cast<uint32_t>(CullOutputStream::MainLate) * kMaxVisibleEntities;
        static constexpr uint32_t OutputStreamInstanceBase(CullOutputStream stream)
        {
            return static_cast<uint32_t>(stream) * kMaxVisibleEntities;
        }
        static constexpr uint32_t OutputStreamCommandBase(CullOutputStream stream,
                                                          uint32_t local_bucket)
        {
            return static_cast<uint32_t>(stream) * kBatchBlockStride + local_bucket;
        }
        static constexpr uint32_t kMeshletWorkItemCapacity = kArenaRows;
        static constexpr uint32_t kLateMeshletWorkItemCapacity = kMaxVisibleEntities;
        static constexpr uint32_t kMeshletWorkItemCountSlotBytes = 16u;
        static constexpr uint32_t kCullDiagnosticRecordCapacity = 65520u;
        static constexpr VkDeviceSize kCullDiagnosticSlotBytes =
            sizeof(CullDiagnosticGPUBufferHeader)
            + VkDeviceSize(kCullDiagnosticRecordCapacity)
                * sizeof(CullDiagnosticGPURecord);
        static_assert(kMeshletWorkItemCapacity >= kArenaRows,
                      "kMeshletWorkItemCapacity 必须覆盖完整 ModelExpansion Arena");
        static_assert(kCullDiagnosticSlotBytes % 16u == 0u,
                      "Cull diagnostic slot must preserve 16-byte address alignment");
        static_assert(kCullDiagnosticSlotBytes <= VkDeviceSize(4u * 1024u * 1024u),
                      "Cull diagnostic slot must fit one bounded buffer capture");

        // T3.1：桶组基址表的行空间必须与竞技场扇区**同形**（同一下标算法
        // `pass * kArenaRowsPerPass + 实体下标`），否则展开侧读到的基址错位。
        static_assert(scene::kModelExpansionBucketBaseRowsPerPass == kArenaRowsPerPass,
                      "kModelExpansionBucketBaseRowsPerPass 与 kMaxVisibleEntities 漂移");
        static_assert(scene::kModelExpansionMaxBucketBaseRows == kArenaRows,
                      "kModelExpansionMaxBucketBaseRows 与 kArenaRows 漂移");

        /// 扇区 0 = 主帧 pass；扇区 1 = 阴影 pass。
        static constexpr uint32_t ArenaSectorBase(uint32_t pass_index)
        {
            return (pass_index < kArenaPasses ? pass_index : 0u) * kArenaRowsPerPass;
        }
        static_assert(static_cast<uint32_t>(CullOutputStream::MainEarly)
                      == RenderPassSlot::Main,
                      "MainEarly instance rows must preserve the main pass sector");
        static_assert(static_cast<uint32_t>(CullOutputStream::Shadow)
                      == RenderPassSlot::Shadow,
                      "Shadow instance rows must preserve the shadow pass sector");

        /// T4c2：批行（`BatchInfoRow`）与每批计数**按 pass 分块**，块内 = `kMaxBatches` 行 +
        /// 1 个溢出槽 ⇒ 两块共 `kArenaPasses * kBatchBlockStride` 行（块 0 = 主帧 pass、
        /// 块 1 = 阴影 pass）。块的**行空间**与竞技场扇区（`ArenaSectorBase`）是两回事：
        /// 前者是"每批的切片起点表"，后者是切片所在的行区。
        static constexpr uint32_t kBatchBlockStride = BatchLayoutStaging::kBlockStride;
        static constexpr uint32_t kCullOutputCommandCount =
            kCullOutputStreamCount * kBatchBlockStride;
        static constexpr uint32_t BatchBlockBase(uint32_t pass_index) { return BatchLayoutStaging::BlockBase(pass_index); }

        /// 批拓扑（`BatchInfoRow.topology`）与派发单位（`dispatch_mode`）分别决定
        /// direct 的元素单位以及是否按 Meshlet 数派发。
        static constexpr uint32_t kBatchTopologyTriangles = BatchLayoutStaging::kTopologyTriangles;  ///< 顶点组→三角形（VertexPassthrough）
        static constexpr uint32_t kBatchTopologyLines     = BatchLayoutStaging::kTopologyLines;  ///< 段→quad（LineQuad；每线程 1 段）
        static constexpr uint32_t kBatchDispatchDirect   = BatchLayoutStaging::kDispatchDirect;
        static constexpr uint32_t kBatchDispatchMeshlet = BatchLayoutStaging::kDispatchMeshlet;
        static constexpr uint32_t kBatchDispatchFlagAllowBackfaceConeCull =
            BatchLayoutStaging::kDispatchFlagAllowBackfaceConeCull;

        /// 批装配期写标签：返回**当前帧槽**标签数组的 CPU 映射（进入时整表清成
        /// `kInvalidBatchTag`）。用法：`tag = BeginBatchTagWrite(pass); tag[entity_index] = b;`
        /// 同时把**本 pass 那一块**批分区清零（防上一帧残留行被本帧标签引用）。
        /// 收尾必须调 `EndBatchLayout(pass, batch_count)`（unmap 标签 + 落**整张**分区表）。
        uint32_t *BeginBatchTagWrite(uint32_t pass_index);

        /// 写一条批分区（CPU 侧暂存，`EndBatchLayout` 时落设备）
        void SetBatchLayout(uint32_t pass_index, uint32_t batch_index, uint32_t row_base, uint32_t capacity,
                            uint32_t topology, uint32_t group_size, uint32_t dispatch_mode,
                            uint32_t dispatch_flags = 0u);

        /// 收尾：unmap 标签 + 写当前帧槽的分区表；失败时不得接管绘制。
        bool EndBatchLayout(uint32_t pass_index, uint32_t batch_count);

        /// 每桶计数缓冲（含末位 overflow 槽）：T5 起**不再当绘制 countBuffer**（绘制条数 =
        /// 桶数，CPU 已知），只作台架逐桶对拍与 overflow 硬判据用。
        ::hgl::render::vulkan::Buffer *GetBatchCounterBuffer() const { return batch_counter_buffer_; }
        /// 桶 b 的计数在缓冲内的字节偏移（当前帧槽 × pass 块 + 桶号）
        uint32_t GetBatchCounterByteOffset(uint32_t pass_index, uint32_t batch_index) const;
        /// overflow 计数（末位槽）的字节偏移
        uint32_t GetOverflowCounterByteOffset(uint32_t pass_index) const;

        /// 台架读回：映射当前帧槽的计数数组（**调用前须 SyncForParityReadback**）。
        /// 返回指针含 `kMaxBatches + 1` 项，末项 = overflow 计数。
        uint32_t *MapCurrentBatchCounters(uint32_t pass_index);
        void      UnmapCurrentBatchCounters();

        /// 台架只读查询：拷贝指定批次当前幸存实例的材质地址行（payload/texture 索引等）。
        /// 前置条件与 MapCurrentBatchCounters 相同：本帧已 SyncForParityReadback 且计数已映射；
        /// 行内容为拷贝，调用方无需也不能 Unmap。越界、未同步、缓冲不可用或容量不足返回 false。
        bool ReadbackBatchMaterialRows(uint32_t pass_index, uint32_t batch_index,
                                       ::hgl::mtl::MaterialInstanceAddresses *out_rows,
                                       uint32_t capacity, uint32_t &out_count) const;

        /// T3.1：**当前帧槽**的展开竞技场地址（`WorldAddresses.addr_model_expansion` 的取值）。
        /// 按槽偏移在内部算好 ⇒ 写表侧不需要知道槽步长；未建块 ⇒ 0（消费者判缺席）。
        uint64_t GetModelExpansionArenaAddress() const;

        /// T3.1：展开分支开关（置 `ModelExpansionArena.flags` 的使能位）。
        /// 关 ⇒ 剔除走传统单实体路径（模板事实字段被忽略 ⇒ 逐字节不变）。
        void SetModelExpansionEnabled(bool enabled) { model_expansion_enabled_ = enabled; }
        bool IsModelExpansionEnabled() const { return model_expansion_enabled_; }

        /// T3.1 + 阶段 1：登记「实体 → 模板组表偏移」（写者 = 批装配期，`RenderBatchPipeline`）。
        /// `pass_index` ∈ [0, kArenaPasses)，`entity_index` ∈ [0, kMaxVisibleEntities)。
        /// 参数是 `AllocateModelGroupBucketSlots` 返回的 pass 内偏移（不是桶号）；
        /// 写入值加上 pass 分区起点，展开侧取 `group_table[写入值 + part.shading_group]`，
        /// 得到该组的块内首桶号，
        /// 再加 `bucket_slot` ⇒ 同一实体的部件可以分流到不同 MaterialBatch。
        /// 未登记 ⇒ `kModelExpansionInvalidBucketBase` ⇒ 展开侧跳过该实体。
        /// 实现委托 `ModelGroupRoutingTables`（下标/偏移规则只在那里）。
        void SetModelEntityGroupOffset(uint32_t pass_index, uint32_t entity_index, uint32_t group_table_offset)
        { model_group_routes.SetEntityGroupOffset(pass_index, entity_index, group_table_offset); }

        /// T3.1：清空当前 pass 的实体桶组基址块（回哨兵）。批装配期每 pass 开头调用一次
        ///（上一帧的基址对本帧批次布局无效）。只清本 pass 那半块 —— 两个 pass 的装配
        /// 在同一帧内先后发生，整表清空会抹掉另一个 pass 已登记的基址。
        void ResetModelBucketBases(uint32_t pass_index)
        { model_group_routes.ResetPassEntityBases(pass_index); }

        /// Model-instance batch CPU staging, isolated per arena pass. Passing
        /// UINT32_MAX resets every pass (frame start / tests).
        void ResetModelBatches(uint32_t pass_index = UINT32_MAX);
        /// Marks an entity slot as a present but empty batch so the shader never
        /// falls back to drawing its root transform as a single model instance.
        bool SetModelBatchEmpty(uint32_t pass_index, uint32_t entity_index);
        bool SetModelBatchMatrices(uint32_t pass_index, uint32_t entity_index, const math::Matrix4f *matrices,
                                   uint32_t count, const math::Vector4f *custom_colors = nullptr);
        bool SetModelBatchExternalMatrices(uint32_t pass_index, uint32_t entity_index, uint64_t matrix_addr,
                                           uint32_t count, uint64_t custom_colors_addr = 0u,
                                           const BufferHandle &managed_matrix_buffer = BufferHandle{});
        bool SetModelBatchExtension(uint32_t pass_index, uint32_t entity_index, const scene::ModelBatchExtensionDesc &extension);
        ModelBatchOutputReservation ReserveModelBatchOutput(uint32_t pass_index, uint32_t instance_count, uint32_t parts_per_instance,
                                                            const ModelBatchOutputEnvelope &limits = {});
        const ModelBatchOutputUsage &GetModelBatchOutputUsage(uint32_t pass_index = 0u) const { return model_batch_output_usage_[pass_index < kArenaPasses ? pass_index : 0u]; }

        /// Per-slot, per-pass GPU output regions. Addresses are stable for the
        /// lifetime of the device buffer; slot regions are only reused after the
        /// cull submission that last wrote them has completed (fence wait).
        struct ModelBatchGpuOutputRegion
        {
            uint64_t decision_addr = 0u;
            uint64_t row_addr = 0u;
            uint64_t command_addr = 0u;
            uint64_t counter_addr = 0u;
            uint64_t history_addr = 0u;
            uint64_t observation_addr = 0u;
        };
        /// F1: CPU-side lease describing the exact observation view/batch/source
        /// identity that produced a GPU observation record.
        struct ModelBatchObservationLease
        {
            bool valid = false;
            uint64_t world_identity = 0u;
            uint64_t observer_identity = 0u;
            uint64_t logical_view_identity = 0u;
            uint64_t outer_epoch = 0u;
            uint64_t entity_identity = 0u;
            uint64_t topology_generation = 0u;
            uint64_t binding_generation = 0u;
            uint64_t layout_identity = 0u;
            uint64_t source_generation = 0u;
            uint32_t draw_version = 0u;
            uint64_t frame_serial = 0u;
        };
        /// Managed frame/pass-scoped indirect draw source for one classified batch.
        /// Rows are compacted proxy rows; commands are finalized by the GPU pass.
        struct ModelBatchGpuDrawSource
        {
            BufferHandle row_buffer{};
            BufferHandle command_buffer{};
            uint64_t row_address = 0u;
            uint64_t command_address = 0u;
            uint64_t indirect_offset = 0u;
            uint32_t row_capacity = 0u;
            uint32_t command_count = 0u;
            uint32_t rows_per_segment = 0u;
            uint32_t pass_index = 0u;
            uint32_t frame_slot = 0u;
            uint64_t source_generation = 0u;
            uint32_t draw_version = 0u;
            uint64_t topology_generation = 0u;
            uint64_t view_identity = 0u;
            uint64_t history_key = 0u;
            uint64_t frame_serial = 0u;
        };
        /// Verifiable model-batch classification result for one slot/pass.
        /// Empty results are real results with a new generation and cleared
        /// counters/command header; old decision/command/observation rows are
        /// not consumable through the draw-source, lease or readback APIs.
        struct ModelBatchResultInfo
        {
            uint64_t generation = 0u;
            uint32_t request_count = 0u;
            bool valid = false;
            bool empty = true;
            bool Consumable() const { return valid && !empty && request_count != 0u; }
        };
        bool GetModelBatchResultInfo(uint32_t slot, uint32_t pass,
                                     ModelBatchResultInfo &out) const;
        bool IsModelBatchGpuOutputReady() const { return model_batch_output_ready_; }
        ModelBatchGpuOutputRegion GetModelBatchGpuOutputRegion(uint32_t slot, uint32_t pass) const;
        /// Resolves the current frame/pass binding for indirect draw consumption.
        /// Returns false on invalidation, frame/pass mismatch or an unprepared region.
        bool GetModelBatchGpuDrawSource(uint32_t pass_index, uint32_t entity_index,
                                        ModelBatchGpuDrawSource &out) const;
        /// 主 cull 的真实队列提交三态：Submitted 提交历史相位/一次性种子；
        /// NotSubmitted 撤销录制期临时状态；Failed/Unknown 冻结不猜、不取消未明预留。
        void NotifyMainCullSubmitStatus(::hgl::render::vulkan::SyncSubmitStatus status);
        bool IsCullCpuStateFrozen() const { return cull_submission_unknown_; }
        bool IsModelBatchHistoryFrozen() const { return model_batch_history_frozen_; }
        /// 兼容旧调用：true=Submitted；false=确定未提交（用于显式回滚/测试注入）。
        void NotifyMainCullSubmitted(bool submission_succeeded);
        /// Writes the reservation's GPU addresses into the extension row for
        /// entity_index and sets the HasExtension flag. Rejects invalid pass,
        /// absent batch, or an unprepared output region (fail-closed).
        bool BindModelBatchGpuOutput(uint32_t pass_index, uint32_t entity_index,
                                     const ModelBatchOutputReservation &reservation,
                                     uint32_t *out_submission_version = nullptr);
        /// Publishes the independent graphics-consumable qualification for the
        /// exact live binding generation. Expansion may consume decisions only
        /// after this succeeds for the same submission version.
        bool PublishModelBatchGpuDrawable(uint32_t pass_index, uint32_t entity_index,
                                          uint64_t source_generation, uint32_t draw_version);
        /// Retrieves the latest bound reservation for one batch slot (D4 diagnostics).
        bool GetModelBatchGpuReservation(uint32_t pass_index, uint32_t entity_index,
                                         ModelBatchOutputReservation &out) const;
        /// Clears HasExtension and the extension valid bit so no stale command
        /// can be consumed after a failed reservation or submission.
        void InvalidateModelBatchExtension(uint32_t pass_index, uint32_t entity_index);
        /// Queues one batch for the GPU classify pass. The decision_addr is
        /// taken from the bound extension when params.decision_addr is zero.
        bool SetModelBatchClassifyParams(uint32_t pass_index, uint32_t entity_index,
                                         const scene::ModelBatchClassifyParams &params,
                                         const uint32_t *ready_bitmap_words = nullptr,
                                         BufferHandle view_meta_handle = {},
                                         const scene::impostor::ImpostorDemandSource *demand = nullptr);
        /// Number of demand packet slots assigned in the latest classified frame.
        uint32_t GetModelBatchDemandSelectedCount(uint32_t slot = 0u) const
        {
            return slot < kCullSubmissionSlots ? model_batch_demand_selected_[slot] : 0u;
        }
        uint64_t GetModelBatchDemandProducerDomain() const
        {
            return model_batch_demand_tickets_.GetProducerDomain();
        }
        bool GetModelBatchDemandSubscription(
            uint64_t ticket,
            scene::impostor::ImpostorDemandSubscription &out) const
        {
            return model_batch_demand_tickets_.MakeSubscription(ticket, out);
        }
        bool ReleaseModelBatchDemandTicket(uint64_t ticket);
        uint32_t GetActiveModelBatchDemandTicketCount() const
        {
            return model_batch_demand_tickets_.GetActiveCount();
        }
        /// Releases demand bindings for slots not present in the current active
        /// entity index set. Returns the number of released bindings.
        uint32_t ReconcileModelBatchDemandBindings(uint32_t pass_index,
                                                   const uint32_t *active_entity_indices,
                                                   uint32_t active_count);
        uint64_t GetModelBatchDemandTicketRefusalCount() const
        {
            return model_batch_demand_ticket_refusals_;
        }
        /// Drains ready host-visible demand feedback packets and merges the
        /// requested layer bitmap per (pass, entity) for live producer wiring.
        void PollModelBatchDemandRequests();
        bool GetModelBatchDemandRequested(uint32_t pass_index, uint32_t entity_index,
                                          uint32_t *out_words, uint32_t &out_layer_count) const;
        /// Diagnostic readback of one bounded demand packet (<=16 per frame, 320B each).
        bool ReadbackModelBatchDemandPacket(uint32_t slot, uint32_t packet_index,
                                            scene::impostor::ImpostorDemandPacket &out) const;
        /// Non-blocking completion poll of the managed host-visible demand ring.
        /// Returns one Ready slot without waiting; caller must release it after use.
        bool PollModelBatchDemandFeedback(uint32_t &out_ring_slot, uint32_t &out_packet_count);
        bool ReadModelBatchDemandFeedback(uint32_t ring_slot, uint32_t packet_index,
                                          scene::impostor::ImpostorDemandPacket &out) const;
        bool ReleaseModelBatchDemandFeedback(uint32_t ring_slot);
        /// Submission result hook from the main frame submit path.
        void CommitModelBatchDemandFeedbackSubmitted(const ::hgl::render::vulkan::GpuSubmissionToken &token);
        void CancelModelBatchDemandFeedbackSubmission();
        void FreezeModelBatchDemandFeedbackSubmission();
        /// Diagnostic readback of one classify decision written by the GPU.
        bool ReadbackModelBatchDecision(uint32_t slot, uint32_t pass, uint32_t index,
                                        scene::ModelBatchDecision &out) const;
        /// Diagnostic range readback of contiguous classify decisions in one copy.
        bool ReadbackModelBatchDecisionRange(uint32_t slot, uint32_t pass,
                                             uint32_t first_index, uint32_t count,
                                             scene::ModelBatchDecision *out) const;
        bool ReadbackModelBatchObservation(uint32_t slot, uint32_t index,
                                           scene::ModelBatchObservationRecord &out) const;
        bool GetModelBatchObservationLease(uint32_t pass_index, uint32_t entity_index,
                                           ModelBatchObservationLease &out) const;
        /// F2a diagnostic: shadow consumer slices bound per explicit owner,
        /// cascade and pass kind. These slices never suppress original models.
        struct ModelBatchShadowObservationSlice
        {
            bool valid = false;
            bool diagnostic_only = true;
            bool suppress_model = false;
            bool orthographic = false;
            uint64_t observation_owner_identity = 0u;
            uint64_t outer_epoch = 0u;
            uint64_t observer_view_identity = 0u;
            uint64_t entity_identity = 0u;
            uint64_t topology_generation = 0u;
            uint64_t binding_generation = 0u;
            uint64_t layout_identity = 0u;
            uint64_t source_generation = 0u;
            uint32_t draw_version = 0u;
            uint32_t cascade_index = 0u;
            uint32_t cascade_count = 0u;
            uint32_t pass_kind = 0u;
            uint32_t command_slot = 0u;
            uint32_t command_count = 0u;
            uint32_t rows_per_segment = 0u;
            uint32_t row_capacity = 0u;
            uint64_t render_sequence = 0u;
            math::Vector4f light_forward{0.0f, 0.0f, -1.0f, 0.0f};
        };
        void BeginModelBatchShadowObservationPass(const math::Matrix4f &light_view,
                                                  const math::Matrix4f &light_proj);
        void ClearModelBatchShadowObservationPass();
        uint32_t GetModelBatchShadowObservationCount() const
        {
            return static_cast<uint32_t>(model_batch_shadow_observations_.GetCount());
        }
        bool GetModelBatchShadowObservation(uint32_t index,
                                            ModelBatchShadowObservationSlice &out) const;
        /// F2 fail-closed eligibility contract for replacing an original model
        /// in an ordinary shadow pass. Production callers currently keep
        /// suppress_model=false until F3 end-to-end acceptance.
        enum class ShadowProxyEligibilityReason : uint32_t
        {
            Ok = 0u,
            NotOrdinaryShadowPass,
            CardOrGenericRoute,
            NotWorldSize,
            FixedPixelSizeProxy,
            NotPureFar,
            ObservationInvalid,
            MissingReadyLightLayer,
            LightDirectionMismatch,
            UnsupportedTransform,
            OriginalCasterFilterFailed,
            CapacityExceeded,
            ProxyRowNotCommitted,
            IndirectCommandNotRecorded,
            BarrierNotReady,
        };
        struct ShadowProxyEligibilityInputs
        {
            bool ordinary_shadow_pass = false;
            bool card_or_generic_route = false;
            bool world_size = false;
            bool fixed_pixel_size_proxy = false;
            bool pure_far = false;
            bool observation_valid = false;
            bool ready_light_layer = false;
            bool light_direction_matches = false;
            bool transform_supported = false;
            bool original_caster_filter_passed = false;
            bool capacity_ok = false;
            bool proxy_row_committed = false;
            bool command_range_recorded = false;
            bool barrier_ready = false;
        };
        struct ShadowProxyEligibilityResult
        {
            bool replace_model = false;
            bool diagnostic_only = true;
            ShadowProxyEligibilityReason reason = ShadowProxyEligibilityReason::NotOrdinaryShadowPass;
        };
        static ShadowProxyEligibilityResult EvaluateShadowProxyEligibility(
            const ShadowProxyEligibilityInputs &inputs);
        /// Diagnostic readback of one compact proxy row written by classify (D4).
        bool ReadbackModelBatchRow(uint32_t slot, uint32_t pass, uint32_t index,
                                   scene::ssbo::InstanceTransformRow &out) const;
        /// Diagnostic readback of one expanded instance custom color row.
        bool ReadbackModelBatchCustomColor(uint32_t index, math::Vector4f &out) const;
        /// Diagnostic readback of one finalized indirect command (D4).
        bool ReadbackModelBatchIndirectCommand(uint32_t slot, uint32_t pass, uint32_t index,
                                               VkDrawMeshTasksIndirectCommandEXT &out) const;
        /// Diagnostic readback of per-request compact count and overflow count (D4).
        bool ReadbackModelBatchCounter(uint32_t slot, uint32_t pass, uint32_t request_index,
                                       uint32_t &out_count, uint32_t &out_overflow) const;
        bool GetModelBatchExtension(uint32_t pass_index, uint32_t entity_index,
                                    scene::ModelBatchExtensionDesc &out) const;
        /// Per-pass arena slice stride in bytes (stored in the pass-0 header padding).
        static constexpr uint32_t GetExpansionArenaPassStrideValue() { return static_cast<uint32_t>(GetExpansionSlotBytesValue()); }
        /// Arena address for one (frame slot, pass) slice.
        uint64_t GetModelExpansionArenaAddress(uint32_t slot, uint32_t pass_index) const;
        static constexpr VkDeviceSize GetExpansionBatchExtensionOffsetValue()
        {
            return kExpansionBatchMatrixOffset
                 + VkDeviceSize(scene::kModelExpansionBatchMatrixCapacity) * sizeof(math::Matrix4f)
                 + VkDeviceSize(scene::kModelExpansionBatchMatrixCapacity) * sizeof(math::Vector4f);
        }
        static constexpr VkDeviceSize GetExpansionSlotBytesValue()
        {
            return GetExpansionBatchExtensionOffsetValue()
                 + VkDeviceSize(scene::kModelExpansionBatchDescCount) * sizeof(scene::ModelBatchExtensionDesc);
        }

        /// ── 阶段 1：二级「shading_group 组基址」表 ────────────────────────────
        ///
        /// 一级表（`SetModelBucketBase`）只给实体**一个**组基址，无法表达"同一实体的部件
        /// 分流到多个 MaterialBatch"。二级表把"实体 → 组基址"换成"实体 → 组表偏移"，
        /// 再由 `组表偏移 + part.shading_group` 取该组的绝对桶号。
        ///
        /// 分配口径：批装配期按 (pass, 模板, 有效绑定) 申请 `group_count` 个连续槽（初值哨兵），
        /// 某组确定归属本批后再回填该槽。未参与本 pass 的组保持哨兵 ⇒ 展开侧
        /// `continue` 掉该部件（如透明件不投阴影）。
        ///
        /// 越界（单 pass 槽数超 `kModelExpansionGroupBucketSlotsPerPass`）= 装配 bug，
        /// 返回 false 由调用方 fail-fast（整批不接管），不做静默截断。
        bool AllocateModelGroupBucketSlots(uint32_t pass_index, uint32_t group_count,
                                          uint32_t *out_offset)
        {
            if (!out_offset)
            {
                uint32_t ignored;
                return model_group_routes.AllocateGroupSlots(pass_index, group_count, ignored);
            }

            return model_group_routes.AllocateGroupSlots(pass_index, group_count, *out_offset);
        }

        /// 回填某一组的组基址（块内相对首桶号）。`offset` 来自 AllocateModelGroupBucketSlots。
        void SetModelGroupBucketBase(uint32_t pass_index, uint32_t offset,
                                     uint32_t group_index, uint32_t bucket_base,
                                     uint32_t material_id = 0, uint32_t texture_id = 0,
                                     bool has_material = false)
        {
            model_group_routes.SetGroupRoute(pass_index, offset, group_index,
                                             bucket_base, material_id, texture_id, has_material);
        }

        /// 清空全部 pass 的组表（回哨兵 + 游标归零）。批装配期每 pass 开头调用
        /// `ResetModelGroupBucketSlots(pass)`（按下标重载见下）。
        void ResetModelGroupBucketSlots() { model_group_routes.ResetAllGroupRoutes(); }
        void ResetModelGroupBucketSlots(uint32_t pass_index) { model_group_routes.ResetPassGroupRoutes(pass_index); }

        /// T6.3：实例自定义数据输出缓冲及 GPU 基址（容量 = kCullOutputRows，16 B/行）
        ::hgl::render::vulkan::Buffer *GetCustomDataOutBuffer() const { return custom_data_out_buffer_; }
        uint64_t GetCustomDataOutAddress() const { return custom_data_out_addr_; }
        ::hgl::render::vulkan::Buffer *GetBoneOffsetOutBuffer() const { return bone_offset_out_buffer_; }
        uint64_t GetBoneOffsetOutAddress() const { return bone_offset_out_addr_; }
        ::hgl::render::vulkan::Buffer *GetMeshletWorkItemBuffer() const { return meshlet_work_item_buffer_; }
        uint64_t GetMeshletWorkItemAddress() const { return meshlet_work_item_addr_; }
        uint64_t GetMeshletWorkItemCountAddress() const { return meshlet_work_item_count_addr_; }
        ::hgl::render::vulkan::Buffer *GetLateMeshletWorkItemBuffer() const { return late_meshlet_work_item_buffer_; }
        ::hgl::render::vulkan::Buffer *GetLateMeshletWorkItemCountBuffer() const { return late_meshlet_work_item_count_buffer_; }
        ::hgl::render::vulkan::Buffer *GetCullDiagnosticBuffer() const { return cull_diagnostic_buffer_; }
        uint64_t GetCullDiagnosticAddress() const;
        uint32_t GetCullDiagnosticRecordCapacity() const;
        uint64_t GetCullDiagnosticCaptureResourceId() const
        {
            return cull_diagnostic_capture_id_;
        }
        void ProcessCullDiagnosticCapture(uint64_t frame_serial,
                                          uint64_t world_id,
                                          bool submission_succeeded);
        uint64_t GetHZBDepthAddress() const { return (hzb_mode_ != HZBMode::Off && hzb_initialized_ && depth_rendered_frames_ > 0) ? hzb_depth_addr_ : 0; }
        uint32_t GetHZBWidth() const { return hzb_width_; }
        uint32_t GetHZBHeight() const { return hzb_height_; }
        uint32_t GetHZBMipCount() const { return (hzb_mode_ != HZBMode::Off && hzb_initialized_ && depth_rendered_frames_ > 0) ? hzb_mip_count_ : 0; }
        void OnResize(const VkExtent2D &extent);
        void InvalidateHistory();
        /// CullIdentity 调试视图会强制打开 `kModelExpansionFlagCullBypass`，该帧主帧
        /// 几何**未经任何实体/部件/meshlet 剔除**，其部件可见性不是两阶段剔除链路的
        /// 产物。若照常发布，会污染下一帧的历史门控与零世代/饥饿审计。
        /// ⇒ 旁路帧只失效历史、不发布新历史。
        static bool ShouldPublishPartHistory(::hgl::render::DebugViewMode mode);
        bool CommitPartHistoryFrame(bool submission_succeeded);
        bool CommitPartHistoryFrameStatus(::hgl::render::vulkan::SyncSubmitStatus status);
        bool MarkPartHistoryWriteContentsProduced();
        bool IsPartHistoryValid() const { return part_history_buffer_.IsHistoryValid(); }
        uint32_t GetPartHistoryReadIndex() const { return part_history_buffer_.GetReadIndex(); }
        uint32_t GetPartHistoryWriteIndex() const { return part_history_buffer_.GetWriteIndex(); }
        /// 采集两阶段剔除诊断：HZB 模式、提交后历史状态、分流计数（仅诊断会话回读）
        /// 与 Active 且 generation == 0 的实体数。仅应在主帧提交后调用。
        CullDiagnostics CollectCullDiagnostics();
        void NotifyDepthRendered() { ++depth_rendered_frames_; }
        /// P4：主视图 inline 剔除的诊断读回必须在**主帧真实提交之后**发布。
        /// RecordInlineMainCull 仅置 pending；本函数由 runner 在提交后调用，
        /// submission_succeeded 取队列提交真实结果，绝不把录制期标成已提交。
        void PublishMainCullDiagnostics(bool submission_succeeded);
        void SetHZBCullingEnabled(bool enabled)
        { hzb_mode_ = enabled ? HZBMode::Single : HZBMode::Off; }
        bool IsHZBCullingEnabled() const { return hzb_mode_ != HZBMode::Off; }
        HZBMode GetHZBMode() const { return hzb_mode_; }
        void SetCullDiagnosticFlags(uint32_t flags) { cull_diagnostic_flags_ = flags & 0xFFFFu; }
        void ClearCullDiagnosticFlags() { cull_diagnostic_flags_ = 0u; }

        /// 读回可见计数（**仅限对拍台架**，T3g）：生产路径零 CPU 同步 ⇒ 本函数
        /// **不等 GPU**，读到的可能是上一已定帧的值。调用方（CPUCullReferenceSystem）
        /// 必须先 `SyncForParityReadback()` 把队列排到本帧 dispatch 完成，否则读数
        /// 与真值有至多一帧漂移——对"每 60 帧一次"的台架采样无碍，但绝不可作为
        /// 生产判据（形态 A 的回灌就是死在这里被退役的，§8.2f）。
        ///
        /// **§3-④（2026-10-11）：前置条件 + 自守卫。** 调用前本帧必须已经"等过 fence"或
        /// "`SyncForParityReadback()`"，二者满足其一才会返回计数；否则**拒绝返回残影**
        /// （一次性报错 + 返回 0，与 `MapCurrentBatchCounters` 的 §9 M6 守卫同一纪律）。
        /// 现有两个调用点都满足：对拍台架先 `SyncForParityReadback()`
        /// （`CPUCullReferenceSystem.cpp:419`）；SSBO dump 在 `WaitLastSubmitFence()` 之后
        /// （`GPUCullSystem.cpp:757-758`）。
        uint32_t GetGPUVisibleCount() const;

        /// **对拍台架专用同步点**（T3g）：等本系统队列最近一次提交完成（fence）。
        /// 只在台架采样帧调用 ⇒ 稳态生产路径 0 同步开销（`channels.perf` 测量运行根本
        /// 不调台架）。非采样帧调它 = 白白 stall ⇒ 别在每帧路径上调。
        bool SyncForParityReadback();

        /// **CPU→GPU 交接沿专用排空**（T3g）：guard 首次接管的那一帧要 `delete`
        /// 批自有 ICB/行表，而它们可能仍被**上一帧主帧 cmd** 引用——自家 fence
        /// 只覆盖自家提交（同队列各批"按序开始、可乱序完成"），等它不够 ⇒
        /// 唯一稳妥 = `vkQueueWaitIdle` 排空。每次交接沿付一次，稳态不付。
        /// （VUID-vkFreeMemory-memory-00677 实测踩中：RPBS_IndirectMeshTaskBuffer
        /// in use by Swapchain_RenderCmdBuffer_0。）

        /// **SSBO DUMP 诊断**：同步读回并向日志 Dump 所有帧槽的计数缓冲、布局缓冲、标签分布与全局幸存数
        void DumpCullSSBOs(const char *stage_tag = "CULL_DUMP");

        /// **形态 B（T3f-2）接管 hook**：本帧 build 之前由 `RenderBatchPipeline::
        /// RunBatching()` 调用（批对象已被 `MaterialBatch::Clear()` 复位成"无表 +
        /// override=false"状态）。前提校验全部通过 ⇒ 四张 gather 表 + icb + count 指向
        /// 剔除输出、置 `gpu_driven_override`（既有契约：跳 sort/ensure/write、每项自成
        /// DrawBatch 给 maxDrawCount 记账）。2026-10-14 批 D：CPU 侧自有行表已整族删除
        /// ⇒ 交接不再需要释放任何 batch 自有 buffer（排空逻辑一并删除）。
        /// T3i：hook 逐批调用（`TryApplyGPUCullOverride` 遍历含几何批），未接管的批
        /// 标签留无效 ⇒ cull 不为其写行（该批本帧**不画**：CPU 绘制批已随 T4c4-3 删除）。
        /// 前提（§8.3/§8.5，一条不满足 ⇒ **该批**不接管 + 一次性报错，绝不让批指向错数据）：
        /// opt-in 开 && 主帧 pass && 批内全
        /// PrimitiveRenderItem && 全 mesh 批 && 批容量 ≤ gather 容量
        /// && 全 item 有 owner 实体（禁 GeometryBufferPool 等无实体项——4-ID 表只覆盖实体）&&
        /// 每实体池行存在 && 非 lines &&
        /// 阴影全默认（receive 事实为 1 且 bias 常态 ⇒ gather 写 0 = 引擎默认，着色侧视 0 为 1.0）。
        /// T3i：逐批调用（`batch_index` = 该批在**本帧分区表**中的槽号，由 guard 装配时
        /// 分配并写入标签/分区；`row_base`/`capacity` 从分区表取，口径唯一）。
        /// @return true = 本帧该批由 GPU gather 输出接管绘制。
        /// T4c3c：`pass_index` 决定切片落**哪个块/扇区**（`BatchBlockBase(pass)`），
        /// 以及写进批的**哪一份**切片（`MaterialBatch::gpu_slice[pass]`）。
        ///
        /// T5（实例化）：一个 MaterialBatch 现在占用**若干连续桶行** `[bucket_first,
        /// bucket_first+bucket_count)`（每桶 = 一种 `geometry_id`），实例行连续占用
        /// `[inst_base, inst_base+inst_rows)`。绘制侧据此只发 `bucket_count` 条
        /// `DrawMeshTasksIndirect`（每条的 `groupCountY` = 该桶幸存数，由 gather 原子累加）。
        bool ApplyGPUCullOverrideHook(MaterialBatch *batch,
                                      uint32_t bucket_first, uint32_t bucket_count,
                                      uint32_t inst_base, uint32_t inst_rows,
                                      uint32_t pass_index);

        // 2026-10-10（审计 §1.1）：`IsOverrideActiveThisFrame()` 已删除 —— 全仓零调用者，且其自注
        //「collect 的 CPU 剔除跳不跳全看它」与实际闸门不符（会误导读者去找错地方）。

        /// 延迟初始化（pipeline/输出缓冲/派发资源）：由**首次 Update 或首次批装配 guard**
        /// 触发（两者都在 render pass 内、设备已绑）。⚠ guard 相位（RenderBatch）早于
        /// Update 相位（RenderFrameSync）⇒ 新世界首帧必须由 guard 侧确保资源就位，
        /// 否则 BeginBatchTagWrite 拿到空缓冲、布局永不落、该世界永不画（RTT 实测）。
        bool EnsureInitialized();

        const HZBDiagnosticHistoryGate &GetHZBHistoryGate() const
        {
            return hzb_history_gate_;
        }
        const HistoryVisibilityBuffer &GetHistoryVisibilityBuffer() const
        {
            return history_visibility_buffer_;
        }

    private:
        // 创建 compute pipeline
        bool CreateComputePipeline();
        bool CreateHZBComputePipeline();

        /// 重建本世界 HZB 缓冲：宽高随主渲染目标变化；按 HZB Mip 链连续分配。
        bool EnsureHZBResources();
        bool ReleaseHZBDepthBuffer();

        /// 将上一帧主深度压缩为 HZB Mip 链（本帧设备地址写入 WorldAddresses）。
        bool DispatchHZB(::hgl::render::vulkan::ComputeCmdBuffer *cmd, uint32_t frame_slot);
        static bool SetupScheduledHZBReduction(FramePassScheduler &scheduler,
                                                void *user_data);
        static bool RecordScheduledHZBReduction(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                void *user_data);
        static bool SetupScheduledCull(FramePassScheduler &scheduler,
                                       void *user_data);
        static bool RecordScheduledCull(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                        void *user_data);

        // S3：清理区间的唯一计算来源。录制与声明共用，避免两处公式漂移。
        static VkDeviceSize CullDrawCountOffset(CullOutputStream stream);
        static VkDeviceSize CullCounterOffset(uint32_t batch_slot,CullOutputStream stream);
        static VkDeviceSize CullCounterBytes();
        static VkDeviceSize CullCommandOffset(CullOutputStream stream);
        static VkDeviceSize CullCommandBytes();
        static VkDeviceSize CullWorkItemOffset(uint32_t batch_slot);
        static VkDeviceSize CullCustomRowsBytes();
        static VkDeviceSize CullBoneOffsetRowsBytes();
        /// S3：把 cull 的每个 buffer 清理区间按与录制路径相同的公式声明到影子规划器。
        bool DeclareCullBufferRanges(FramePassScheduler &scheduler,
                                     CullPhaseMode phase_mode);
        bool RecordHZBReduction(::hgl::render::vulkan::CommandBuffer *cmd,
                                ::hgl::render::vulkan::Texture2D *depth_tex,
                                bool transition_depth_layout);

        // 创建输出 buffer
        bool CreateOutputBuffers();

        /// T3.1：写**当前帧槽**的展开竞技场（flags + L2W 展开段基址/容量 + 实体桶组基址表）。
        /// 只写本帧槽那一份；调用点在 Update 的 `WaitForCullSlot` 之后（此时该槽不在飞）。
        void WriteModelExpansionArena(uint32_t slot, uint32_t pass_index);

        /// T3.1：展开竞技场每帧槽字节数 = 16B 对齐头部（含模型展开与 Early/Late 地址契约）
        /// + 实体桶组基址表（`u32 × kModelExpansionMaxBucketBaseRows`）
        /// + 二级组路由表（uvec4: 桶基址、有效材质、有效纹理、覆盖有效位）。
        /// 两张表都紧跟头部 ⇒ `bucket_base_addr = 槽基址 + kExpansionHeaderBytes`，
        /// `group_bucket_base_addr = 槽基址 + kExpansionGroupBucketOffset`（16 B 对齐）。
        static constexpr VkDeviceSize kExpansionHeaderBytes = scene::kModelExpansionHeaderBytes;
        static constexpr VkDeviceSize kExpansionGroupBucketOffset =
            kExpansionHeaderBytes + VkDeviceSize(scene::kModelExpansionMaxBucketBaseRows) * 4;
        static constexpr VkDeviceSize kExpansionBatchDescOffset =
            kExpansionGroupBucketOffset + VkDeviceSize(scene::kModelExpansionMaxGroupBucketSlots) * sizeof(math::Vector4u);
        static constexpr VkDeviceSize kExpansionBatchMatrixOffset =
            kExpansionBatchDescOffset
            + VkDeviceSize(scene::kModelExpansionBatchDescCount) * sizeof(scene::ModelBatchEntityDesc);
        static constexpr VkDeviceSize kExpansionBatchExtensionOffset =
            kExpansionBatchMatrixOffset
            + VkDeviceSize(scene::kModelExpansionBatchMatrixCapacity) * sizeof(math::Matrix4f)
            + VkDeviceSize(scene::kModelExpansionBatchMatrixCapacity) * sizeof(math::Vector4f);
        static constexpr VkDeviceSize kExpansionSlotBytes =
            kExpansionBatchExtensionOffset
            + VkDeviceSize(scene::kModelExpansionBatchDescCount) * sizeof(scene::ModelBatchExtensionDesc);
        static_assert(sizeof(math::Vector4u) == 16u, "Group routes must match GLSL uvec4");
        static_assert(kExpansionBatchDescOffset % 16u == 0u, "batch descriptors must be 16B aligned");
        static_assert(kExpansionBatchMatrixOffset % 16u == 0u, "batch matrices must be 16B aligned");
        static_assert(kExpansionBatchExtensionOffset % 16u == 0u, "batch extension table must be 16B aligned");

        static_assert(kExpansionGroupBucketOffset % 16u == 0u,
                      "二级组基址表必须 16B 对齐（buffer_reference 取址承诺）");

        /// 一次性创建派发资源（T3g）：队列（fence 环 = 帧槽数）+ 命令缓冲环。
        /// 泄漏修复的本体：这些对象**只在这里 new 一次**，`Shutdown()` 显式释放。
        bool CreateDispatchResources();

        /// Wait before either rewriting this slot's CPU inputs or re-recording its command.
        bool WaitForCullSlot(uint32_t slot);

        /// rh6-compute：把 cull dispatch 触碰的 GPU 缓冲用途登记进命令单元的 use set。
        /// 口径：cull **写**的表（可见索引 / 间接命令 / 绘制计数 / L2W / cmds / mtl /
        /// 批计数器）记 `Write`；cull **读**的表（批标签 / 批信息 / 逐实例色）记 `Read`。
        /// 句柄未创建时由 `RecordComputeUse` 静默跳过（可选缓冲不该在接线处漏判空）。
        /// 经 `GetWorldAddresses...` 裸设备地址访问的帧表不是 `BufferHandle`，
        /// 其生命周期由 `GPUResources` / `GlobalSSBOBufferRegistry` 自行管理，此处不登记。
        bool RecordCullDispatchUses(::hgl::render::vulkan::CommandBuffer *cmd, uint32_t pass_index);
        void AbortBatchTagWrite();

    private:
        ECSContext* context_ = nullptr;
        ::hgl::render::vulkan::Device* device_ = nullptr;
        scene::BufferManager* buffer_manager_ = nullptr;
        bool initialized_ = false;
        bool shutdown_resources_pending_ = false;

        // Compute pipeline
        ::hgl::render::vulkan::ComputePipeline* compute_pipeline_ = nullptr;
        ::hgl::render::vulkan::ComputePipeline* hzb_compute_pipeline_ = nullptr;

        /// 两个 compute 核的本体身份（建管线时取得）：派发前据此登记 Read 用途。
        PipelineHandle compute_pipeline_handle_;
        PipelineHandle hzb_compute_pipeline_handle_;

        // 输出 buffer
        ::hgl::render::vulkan::Buffer *visible_indices_buffer_ = nullptr;
        ::hgl::render::vulkan::IndirectMeshTaskBuffer *indirect_commands_buffer_ = nullptr;  // 改为 ::hgl::render::vulkan::IndirectMeshTaskBuffer
        ::hgl::render::vulkan::Buffer *draw_count_buffer_ = nullptr;

        // ── T3i：批标签 / 分区 / 计数（按帧槽分份；CPU 只写当前份）──
        ::hgl::render::vulkan::Buffer *batch_tag_buffer_ = nullptr;      // kSlots × kMaxVisibleEntities × u32
        ::hgl::render::vulkan::Buffer *batch_info_buffer_ = nullptr;     // kSlots × kMaxBatches × 8 B
        ::hgl::render::vulkan::Buffer *batch_counter_buffer_ = nullptr;  // kSlots × output streams × kBatchBlockStride × u32
        uint64_t batch_tag_addr_ = 0;
        uint64_t batch_info_addr_ = 0;
        uint64_t batch_counter_addr_ = 0;

        // ── T3.1：GPU 模型展开竞技场（按帧槽分份；内容由本系统在 Update 期写当前槽）──
        //   `l2w_base_row` 逐帧变 ⇒ 必须按槽分份（单份会被下一帧覆写在途矩阵段指针）。
        ::hgl::render::vulkan::Buffer *expansion_arena_buffer_ = nullptr;  // kSlots × kArenaPasses × kExpansionSlotBytes
        uint64_t expansion_arena_addr_ = 0;
        // ── C3a：GPU 批次分类输出区（按帧槽 × pass 分份）──
        ::hgl::render::vulkan::Buffer *model_batch_decision_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *model_batch_row_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *model_batch_command_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *model_batch_counter_buffer_ = nullptr;
        BufferHandle model_batch_decision_handle_;
        BufferHandle model_batch_row_handle_;
        BufferHandle model_batch_command_handle_;
        BufferHandle model_batch_counter_handle_;
        uint64_t model_batch_decision_addr_ = 0;
        uint64_t model_batch_row_addr_ = 0;
        uint64_t model_batch_command_addr_ = 0;
        uint64_t model_batch_counter_addr_ = 0;
        bool model_batch_output_ready_ = false;
        // D0a：GPU 分类 compute 管线与每帧活动批次参数。
        struct ModelBatchClassifyRequest
        {
            uint32_t entity_index = 0u;
            uint32_t pass = 0u;
            scene::ModelBatchClassifyParams params{};
            uint32_t ready_bitmap_words[64] = {};
            BufferHandle view_meta_handle{};
            scene::impostor::ImpostorDemandSource demand{};
            uint64_t demand_ticket = 0u;
            bool demand_enabled = false;
            uint64_t demand_addr = 0u;
        };
        struct ModelBatchDemandBinding
        {
            uint32_t pass = 0u;
            uint32_t entity = 0u;
            scene::impostor::ImpostorDemandSubscriptionKey key{};
            uint64_t ticket = 0u;
        };
        ValueArray<ModelBatchShadowObservationSlice> model_batch_shadow_observations_;
        uint64_t model_batch_shadow_observation_sequence_ = 0u;
        struct ModelBatchDemandRequested
        {
            uint32_t pass = 0u;
            uint32_t entity = 0u;
            uint32_t layer_count = 0u;
            uint32_t words[scene::impostor::kImpostorDemandWordCount] = {};
        };
        ValueArray<ModelBatchDemandBinding> model_batch_demand_bindings_;
        scene::impostor::ImpostorDemandTicketRegistry model_batch_demand_tickets_;
        ValueArray<ModelBatchDemandRequested> model_batch_demand_requests_;
        uint64_t model_batch_demand_ticket_refusals_ = 0u;
        void ClearModelBatchDemandRequested(uint32_t pass_index, uint32_t entity_index);
        bool AcquireModelBatchDemandTicket(
            uint32_t pass_index, uint32_t entity_index,
            const scene::impostor::ImpostorDemandSubscriptionKey &key,
            uint64_t &out_ticket);
        void ReleaseModelBatchDemandBinding(uint32_t pass_index, uint32_t entity_index);
        struct ModelBatchGpuBinding
        {
            ModelBatchOutputReservation reservation{};
            bool valid = false;
            uint32_t frame_slot = 0u;
            uint64_t source_generation = 0u;
            uint32_t draw_version = 0u;
            uint64_t topology_generation = 0u;
            uint64_t view_identity = 0u;
            uint64_t history_key = 0u;
            uint64_t frame_serial = 0u;
            uint64_t world_identity = 0u;
            uint64_t observer_identity = 0u;
            uint64_t logical_view_identity = 0u;
            uint64_t outer_epoch = 0u;
            uint64_t entity_identity = 0u;
            uint64_t binding_generation = 0u;
            uint64_t layout_identity = 0u;
        };
        ValueArray<ModelBatchGpuBinding> model_batch_gpu_bindings_[kArenaPasses];
        uint64_t model_batch_gpu_binding_serial_ = 0u;
        ModelBatchResultState model_batch_results_[kCullSubmissionSlots][kArenaPasses];
        uint64_t model_batch_result_serial_ = 0u;
        void InvalidateModelBatchOutputs(uint32_t pass_index);
        void InvalidateModelBatchResult(uint32_t slot, uint32_t pass);
        const ModelBatchResultState &GetModelBatchResultState(uint32_t slot, uint32_t pass) const
        {
            static const ModelBatchResultState invalid{};
            return slot < kCullSubmissionSlots && pass < kArenaPasses
                ? model_batch_results_[slot][pass] : invalid;
        }
        ::hgl::render::vulkan::ComputePipeline *model_batch_classify_pipeline_ = nullptr;
        PipelineHandle model_batch_classify_pipeline_handle_;
        ::hgl::render::vulkan::ComputePipeline *model_batch_finalize_pipeline_ = nullptr;
        PipelineHandle model_batch_finalize_pipeline_handle_;
        ::hgl::render::vulkan::Buffer *model_batch_params_buffer_ = nullptr;
        BufferHandle model_batch_params_handle_;
        uint64_t model_batch_params_addr_ = 0;
        /// Set when the last WriteModelExpansionArena failed to upload params.
        bool model_batch_params_upload_failed_[kArenaPasses] = {};
        /// Per-view, read/write separated LOD history (history_key validated per entry).
        static constexpr uint32_t kModelBatchHistoryViewSlots = 8u;
        struct ModelBatchHistoryView
        {
            uint64_t view_identity = 0u;
            uint64_t last_use_serial = 0u;
            uint32_t read_phase = 0u;
            bool valid = false;
        };
        ModelBatchHistoryView model_batch_history_views_[kArenaPasses][kModelBatchHistoryViewSlots];
        ModelBatchHistoryView model_batch_history_views_backup_[kArenaPasses][kModelBatchHistoryViewSlots];
        bool model_batch_history_backup_valid_ = false;
        bool model_batch_history_frozen_ = false;
        bool model_batch_history_slot_used_[kArenaPasses][kModelBatchHistoryViewSlots] = {};
        bool model_batch_history_commit_ready_[kArenaPasses] = {};
        uint64_t model_batch_history_use_serial_ = 0u;
        uint64_t model_batch_history_backup_serial_ = 0u;
        uint32_t AcquireModelBatchHistoryView(uint32_t pass, uint64_t view_identity);
        void ClearModelBatchHistoryState();
        ::hgl::render::vulkan::Buffer *model_batch_history_buffer_ = nullptr;
        BufferHandle model_batch_history_handle_;
        uint64_t model_batch_history_addr_ = 0;
        ::hgl::render::vulkan::Buffer *model_batch_ready_bitmap_buffer_ = nullptr;
        BufferHandle model_batch_ready_bitmap_handle_;
        uint64_t model_batch_ready_bitmap_addr_ = 0;
        ::hgl::render::vulkan::Buffer *model_batch_demand_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *model_batch_observation_buffer_ = nullptr;
        BufferHandle model_batch_observation_handle_;
        uint64_t model_batch_observation_addr_ = 0;
        BufferHandle model_batch_demand_handle_;
        uint64_t model_batch_demand_addr_ = 0;
        uint32_t model_batch_demand_selected_[kCullSubmissionSlots] = {};
        uint32_t model_batch_demand_rotation_ = 0u;
        enum class DemandFeedbackSlotState : uint8_t
        {
            Free = 0,
            Recording = 1,
            InFlight = 2,
            Ready = 3,
            Unknown = 4,   ///< 提交结果不明确：冻结槽位，不回收也不交付
        };
        struct ModelBatchDemandFeedbackSlot
        {
            DemandFeedbackSlotState state = DemandFeedbackSlotState::Free;
            uint32_t packet_count = 0u;
            ::hgl::render::vulkan::GpuSubmissionToken token{};
        };
        ::hgl::render::vulkan::Buffer *model_batch_demand_feedback_buffer_ = nullptr;
        BufferHandle model_batch_demand_feedback_handle_{};
        ModelBatchDemandFeedbackSlot model_batch_demand_feedback_slots_[
            scene::impostor::kImpostorDemandFeedbackRingSlots]{};
        uint32_t model_batch_demand_feedback_recording_slot_ = UINT32_MAX;
        void PollModelBatchDemandFeedbackSlots();
        bool PrepareModelBatchDemand(uint32_t slot, uint32_t pass_index);
        ValueArray<ModelBatchClassifyRequest> model_batch_classify_requests_[kArenaPasses];
        bool CreateModelBatchClassifyPipeline();
        void InvalidateModelBatchPassExtensions(uint32_t pass_index);
        bool RecordModelBatchClassify(::hgl::render::vulkan::RenderCmdBuffer *cmd, uint32_t slot, uint32_t pass);
        bool     model_expansion_enabled_ = true;                ///< 展开分支使能（写 arena.flags）
        ValueArray<scene::ModelBatchEntityDesc> model_batch_descs_[kArenaPasses];
        ValueArray<scene::ModelBatchExtensionDesc> model_batch_extensions_[kArenaPasses];
        ModelBatchOutputUsage model_batch_output_usage_[kArenaPasses];
        /// 显式受管批次矩阵缓冲；登记到 cull 命令的 Read 用途，由 BufferManager 延迟退休。
        ValueArray<BufferHandle> model_batch_external_handles_[kArenaPasses];
        ValueArray<math::Matrix4f> model_batch_matrices_[kArenaPasses];
        ValueArray<math::Vector4f> model_batch_colors_[kArenaPasses];

        /// 实体 → 模板素材桶组基址（一级表）+ 二级 shading_group 组路由表。
        /// 下标/偏移规则**只**在 `ModelGroupRoutingTables` 内存在（分区唯一权威来源）。
        ModelGroupRoutingTables model_group_routes;

        /// 批分区装配的 CPU 暂存（每 pass 一块批行表 + 本帧批数 + 校验）。
        /// 分区/偏移/块基址规则的**唯一权威**；设备 Map/Unmap 与队列等待仍在本系统。
        BatchLayoutStaging batch_layout;

        uint32_t *batch_tag_cpu_ = nullptr;           ///< 当前帧槽标签数组的映射
        uint32_t  batch_tag_cpu_slot_ = UINT32_MAX;   ///< 映射对应的帧槽（换槽重映射）
        uint32_t  batch_tag_cpu_pass_ = UINT32_MAX;
        uint32_t *batch_counter_cpu_ = nullptr;       ///< 台架读回时的映射
        uint32_t counters_sync_frame_ = 0xFFFFFFFFu;  ///< §9 M6：最近一次 SyncForParityReadback 的帧号（Map 前校验）

        /// §3-④：fence 路径的记账（`WaitLastSubmitFence()` 成功之后置位）——
        /// `GetGPUVisibleCount` 的自守卫据此判定"本帧已可安全读回"。
        /// 为什么不用 `counters_sync_frame_` 一个判据：那条只由 `SyncForParityReadback()` 记账，
        /// 而 fence 路径不经过它 ⇒ 单用会误报。
        uint32_t readback_ready_frame_ = 0xFFFFFFFFu;
        mutable bool readback_guard_warned_ = false;   ///< 自守卫的一次性告警（每实例，非进程级）

        // 形态 B（T3f-2）gather 输出（容量 = kMaxVisibleEntities；被接管批直接指向它们）
        ::hgl::render::vulkan::Buffer *l2w_out_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *cmds_out_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *mtl_out_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *custom_data_out_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *bone_offset_out_buffer_ = nullptr;
        ::hgl::render::vulkan::Buffer *meshlet_work_item_buffer_ = nullptr;
        uint64_t meshlet_work_item_addr_ = 0;
        ::hgl::render::vulkan::Buffer *meshlet_work_item_count_buffer_ = nullptr;
        uint64_t meshlet_work_item_count_addr_ = 0;
        ::hgl::render::vulkan::Buffer *late_meshlet_work_item_buffer_ = nullptr;
        uint64_t late_meshlet_work_item_addr_ = 0;
        ::hgl::render::vulkan::Buffer *late_meshlet_work_item_count_buffer_ = nullptr;
        uint64_t late_meshlet_work_item_count_addr_ = 0;
        ::hgl::render::vulkan::Buffer *cull_diagnostic_buffer_ = nullptr;
        uint64_t cull_diagnostic_addr_ = 0;
        uint64_t cull_diagnostic_capture_id_ = 0;
        uint64_t cull_diagnostic_capture_serial_ = 0;
        ::hgl::render::vulkan::Buffer *hzb_depth_buffer_ = nullptr;
        ::hgl::render::vulkan::Texture2D *scheduled_hzb_depth_ = nullptr;
        uint64_t hzb_depth_addr_ = 0;
        uint32_t hzb_width_ = 0;
        uint32_t hzb_height_ = 0;
        uint32_t hzb_mip_count_ = 0;
        bool hzb_initialized_ = false;
        uint32_t depth_rendered_frames_ = 0;
        HZBDiagnosticHistoryGate hzb_history_gate_;
        HistoryVisibilityBuffer history_visibility_buffer_;
        PartHistoryVisibilityBuffer part_history_buffer_;
        ClusterLodSelection cluster_lod_;
        /// 逐实例自定义色输出的**一次性白充填**闩。缓冲建出来是零（Vulkan 保证），
        /// 而零 = 「加色乘子 0」= 纯黑。着色器侧 `ResolveInstanceCustomColor()`
        /// 的语义默认是 `vec4(1.0)`（无逐实例色 = 不做调制），但那只覆盖
        /// 「地址为 0」的情形；地址一旦发布，未写过该行的实例就会读到零 ⇒ 画出来全黑。
        /// 典型的「未写过」实例：CPU 驱动绘制的各条管线（线条 / 文字 / 天空盒 / 精灵）
        /// 都是 `first_instance = 0`，`gl_InstanceIndex` 恒 0 ⇒ 一律读第 0 行。
        /// 所以首帧派发时把整表充填成 1.0，使「没写过」= 中性色而不是黑色。
        bool custom_data_out_seeded_ = false;
        bool bone_offset_out_seeded_ = false;
        bool custom_data_out_seed_pending_ = false;
        bool bone_offset_out_seed_pending_ = false;
        bool cull_submission_unknown_ = false;

        // ── 派发资源（T3g：生命周期一次化，修每帧 new 队列/命令缓冲的泄漏）──
        // 队列一份：fence 环深度 = 帧槽数（Queue::Submit 自动轮转 fence）；
        // 与绘制共用 attr->graphics_queue；共享输出的重用和消费还必须通过 GPU 内存屏障排序。
        ::hgl::render::vulkan::Queue *cull_queue_ = nullptr;
        // 命令缓冲：单提交切片；重录前等待该 cmd
        // 上次提交对应的 fence 槽；帧槽与 fence 槽独立记账，避免跳过派发时错配。
        ::hgl::render::vulkan::ComputeCmdBuffer *cull_cmds_[kCullSubmissionSlots] = {};
        uint32_t cull_cmd_fence_slots_[kCullSubmissionSlots] = {};
        bool cull_cmd_submitted_[kCullSubmissionSlots] = {};
        /// rh6-compute：本槽上次提交的凭据，槽位复用/关闭时据此向 use set 回报完成。
        /// 与 `cull_cmd_submitted_` 同步置位/清零——只有 fence 槽号不足以证明完成，
        /// 队列的 `IsSubmissionComplete` 需要 (queue_instance, submit_serial) 身份。
        ::hgl::render::vulkan::GpuSubmissionToken cull_submit_tokens_[kCullSubmissionSlots] = {};
        uint32_t dispatch_count_ = 0;   ///< 成功派发帧数（IsDispatchSettled 判据）
        uint64_t draw_count_capture_id_ = 0;
        uint64_t draw_count_capture_serial_ = 0;
        /// 两阶段诊断：Late 侧工作项/计数与 arena 的读回注册位。
        /// 注册后仍须**逐帧** `ProcessBuffer`，否则桥接侧请求会永久停留在 Queued。
        uint64_t expansion_arena_capture_id_ = 0;
        uint64_t expansion_arena_capture_serial_ = 0;
        uint64_t meshlet_work_item_capture_id_ = 0;
        uint64_t meshlet_work_item_capture_serial_ = 0;
        uint64_t meshlet_work_item_count_capture_id_ = 0;
        uint64_t meshlet_work_item_count_capture_serial_ = 0;
        uint64_t late_meshlet_work_item_capture_id_ = 0;
        uint64_t late_meshlet_work_item_capture_serial_ = 0;
        uint64_t late_meshlet_work_item_count_capture_id_ = 0;
        uint64_t late_meshlet_work_item_count_capture_serial_ = 0;
        /// 绘制命令表（`MeshDrawCommand{geometry_id, first_instance}`）：task 阶段
        /// 的 `instance_row` 完全由这里的 `first_instance` 决定，此前不可读。
        uint64_t cmds_out_capture_id_ = 0;
        uint64_t cmds_out_capture_serial_ = 0;
        uint64_t batch_counter_capture_id_ = 0;
        uint64_t batch_counter_capture_serial_ = 0;
        uint64_t batch_info_capture_id_ = 0;
        uint64_t batch_info_capture_serial_ = 0;
        uint64_t batch_tag_capture_id_ = 0;
        uint64_t batch_tag_capture_serial_ = 0;
        uint64_t visible_indices_capture_id_ = 0;
        uint64_t visible_indices_capture_serial_ = 0;
        uint64_t l2w_out_capture_id_ = 0;
        uint64_t l2w_out_capture_serial_ = 0;
        uint64_t mtl_out_capture_id_ = 0;
        uint64_t mtl_out_capture_serial_ = 0;
        uint64_t custom_data_out_capture_id_ = 0;
        uint64_t custom_data_out_capture_serial_ = 0;
        /// 展开段矩阵表的真身（`pc_root.addr_l2w`）：`mats[late_l2w_base_row + row]`。
        /// 该段若未写，矩阵为全零 ⇒ 几何塌到原点、剔除测试全部静默放行。
        ::hgl::render::vulkan::Buffer *l2w_data_buffer_ = nullptr;
        uint64_t l2w_data_capture_id_ = 0;
        uint64_t l2w_data_capture_serial_ = 0;
        /// 两阶段（scheduled）剔除路径不经旧的 `cull_queue_->Submit` 汇总点，
        /// 因此不能只靠那条路径发布读回。submission_succeeded 必须是调用点对应
        /// 提交的真实结果：ShadowCull 独立提交后传 true；主帧经 PublishMainCullDiagnostics
        /// 在真实提交后传队列结果。录制期不得调用本函数冒充已提交。
        void PublishDiagnosticCaptures(bool submission_succeeded);
        /// 主帧 inline 剔除已录制、等待真实提交后发布读回的标记。
        bool main_cull_publish_pending_ = false;
        /// 诊断台架（P2-2）：HZB Mip 链整缓冲读回的注册位。仅在 DebugBridge 开启时注册；
        /// 只有存在挂起读回请求的帧才真正派发 HZB reduce，不改变生产帧的 GPU 工作量。
        uint64_t hzb_capture_id_ = 0;
        uint64_t hzb_capture_serial_ = 0;

        /// 生产 Hi-Z 遮挡剔除开关。
        HZBMode hzb_mode_ = HZBMode::Single;
        bool hzb_mode_config_valid_ = true;
        uint32_t cull_diagnostic_flags_ = 0u;
        /// `ULRE_CULL_FAULT` 注入的故障位：整轮测试常驻，不受逐帧诊断请求的
        /// `ClearCullDiagnosticFlags()` 影响（验收台架 D1-D4 依赖此粘性）。
        uint32_t cull_fault_env_mask_ = 0u;
        bool cull_fault_config_valid_ = true;

        /// scheduled HZB 归约的 pass 上下文：区分 early/final/single，
        /// 供本帧构建来源诊断。槽位按帧复用，避免裸 `this` 丢失 pass 身份。
        struct ScheduledHZBReductionContext
        {
            GPUCullSystem *system = nullptr;
            uint32_t mask = 0u;
        };
        static constexpr uint32_t kMaxScheduledHZBReductions = 4u;
        ScheduledHZBReductionContext scheduled_hzb_contexts_[kMaxScheduledHZBReductions] = {};
        uint32_t scheduled_hzb_context_count_ = 0u;
        uint32_t scheduled_hzb_context_frame_ = 0xFFFFFFFFu;

        /// S3：scheduled cull pass 的上下文（相位 + 所属系统）。
        struct ScheduledCullContext
        {
            GPUCullSystem *system = nullptr;
            CullPhaseMode phase = CullPhaseMode::SinglePhase;
        };
        static constexpr uint32_t kMaxScheduledCulls = 4u;
        ScheduledCullContext scheduled_cull_contexts_[kMaxScheduledCulls] = {};
        uint32_t scheduled_cull_context_count_ = 0u;
        uint32_t scheduled_cull_context_frame_ = 0xFFFFFFFFu;
        uint32_t hzb_stats_frame_ = 0xFFFFFFFFu;
        uint32_t hzb_build_mask_ = 0u;
        uint32_t hzb_reduce_count_ = 0u;
        bool hzb_stats_reversed_z_ = false;

        /// 批 1.3 C5：一次性告警闩改**每实例**（每个世界一个 GPUCullSystem 实例 ⇒ 实例级 = 世界级）。
        /// 原 `static bool` 是**进程级** ⇒ 第一个世界报过之后，第二个世界（如离屏世界）
        /// 的同类配置错误被永久静默，排查时看不见。
        bool reported_misaligned_rows_ = false;
        bool reported_unsynced_map_    = false;

        // ── 句柄登记（rh4-dc-cull：身份 + 生命周期门控）──────────────────
        // 与上方 ::hgl::render::vulkan::Buffer* 一一对应；Shutdown 走 ReleaseDeviceBuffer。
        BufferHandle visible_indices_handle_;
        BufferHandle indirect_commands_handle_;
        BufferHandle draw_count_handle_;
        BufferHandle batch_tag_handle_;
        BufferHandle batch_info_handle_;
        BufferHandle batch_counter_handle_;
        BufferHandle expansion_arena_handle_;
        BufferHandle l2w_out_handle_;
        BufferHandle cmds_out_handle_;
        BufferHandle mtl_out_handle_;
        BufferHandle custom_data_out_handle_;
        BufferHandle bone_offset_out_handle_;
        BufferHandle meshlet_work_item_handle_;
        BufferHandle meshlet_work_item_count_handle_;
        BufferHandle late_meshlet_work_item_handle_;
        BufferHandle late_meshlet_work_item_count_handle_;
        BufferHandle cull_diagnostic_handle_;
        BufferHandle hzb_depth_handle_;

        // 设备地址（BDA）
        uint64_t visible_indices_addr_ = 0;
        uint64_t indirect_commands_addr_ = 0;
        uint64_t draw_count_addr_ = 0;
        uint64_t l2w_out_addr_ = 0;    // 形态 B gather 三表地址（push constant 下发用）
        uint64_t cmds_out_addr_ = 0;
        uint64_t mtl_out_addr_ = 0;
        uint64_t custom_data_out_addr_ = 0;
        uint64_t bone_offset_out_addr_ = 0;

        static constexpr uint32_t kWorkGroupSize = 64;
    };
}
