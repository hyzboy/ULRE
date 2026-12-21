#pragma once
#include <hgl/ecs/render/SystemPhases.h>

#include <hgl/ecs/core/system/System.h>
#include <hgl/ecs/core/FrameLaneWaitSet.h>
#include <hgl/ecs/core/render/TargetPassRequest.h>
#include <hgl/ecs/core/render/RenderFrameCache.h>
#include <hgl/ecs/core/render/ScenePipelineMode.h>
#include <hgl/ecs/core/render/FixedPathConfig.h>
#include <hgl/ecs/core/RenderPassScopeState.h>
#include <hgl/ecs/core/MainFrameTopologyState.h>
#include <hgl/ecs/core/AdaptivePhaseGraphCache.h>
#include <hgl/ecs/support/render/FramePassScheduler.h>
#include <hgl/type/Smart.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VkFwd.h>
#include <hgl/core/ProfileFrameCoordinator.h>
#include <hgl/core/ProfileFrameStore.h>
#include <hgl/ecs/support/render/RenderProfileRuntime.h>

namespace hgl
{
    namespace render
    {



    }
}

namespace hgl::ecs
{
    class ECSContext;
    class System;
    class RenderSystemCore;

    /**
     * WorldRenderRunner —— 渲染执行器。
     *
     * 职责：
     * - 渲染帧生命周期管理（BeginManagedRenderFrame / EndManagedRenderFrame）
     * - 离屏渲染与 Pass 调度（RenderTo / RenderDrawOnly）
     * - 渲染管线阶段驱动（RunRenderPhaseUpdates / RunRenderSystemsInRange）
     * - 渲染帧缓冲提交与上传协调（PrepareRenderPassSetup / SyncRenderTargetViewportToExtent）
     * - 拓扑状态与自适应渲染图调度
     */
    class WorldRenderRunner
    {
    public:
        using RenderSystemOverrideFn =
            void (*)(System *,::hgl::render::vulkan::RenderCmdBuffer *,float,void *);

    private:
        ECSContext *context = nullptr;

        AutoDelete<RenderSystemCore> render_core;
        RenderFrameCache render_frame_cache;
        uint32_t frame_index = 0;
        FrameLaneWaitSet lane_waits;
        uint64_t render_diagnostic_world_id = 0;
        uint64_t render_submission_serial = 0;
        ::hgl::render::vulkan::RenderCmdBuffer *current_render_cmd = nullptr;
        FramePassScheduler frame_pass_scheduler;
        ::hgl::render::vulkan::RenderPassOptions frame_render_options;

        /// rh6-shadow：阴影附件用途登记被拒的 warn-once 闩（每进程一次，不阻断绘制）。
        bool shadow_use_refused_logged_ = false;

        /// 单版本世界数据保护等待的累计观测（仅供基准/诊断，不参与决策）。
        uint64_t prepare_wait_idle_calls_ = 0;
        uint64_t prepare_wait_idle_ns_ = 0;

        MainFrameTopologyState main_frame_topology;
        RenderPassScopeState pass_scope;
        ScenePipelineMode scene_pipeline_mode = ScenePipelineMode::StandardLitCSM;

        // 固定路径配置：pending 由 setter 写；冻结快照只在本帧起点写、帧内只读。
        FixedPathOptions  pending_fixed_path_options;
        FixedPathSnapshot fixed_path_snapshot;
        /// 最近一次 TestMRT 固定序列实际执行的步骤下标（证据用，不参与决策）。
        ValueArray<uint32_t> test_mrt_executed_steps;
        /// 冻结快照的自增帧代次（供捕获/::hgl::render::vulkan::SyncTrace 关联同一帧的配置内容）。
        uint64_t fixed_path_frame_serial = 0u;
        /// 托管帧起点的捕获代次（P2 快照帧关联；先于一切帧内工作自增）。
        uint64_t capture_epoch_id = 0u;
        /// 本帧 ::hgl::render::vulkan::DebugSnapshotGPU 帧令牌；0=本帧无快照工作。
        uint64_t snapshot_frame_token = 0u;
        /// P3：托管帧嵌套深度（0=无活动帧；1=最外层主帧；>1=CSM/离屏嵌套帧）。
        /// 仅最外层分配 epoch/PrepareFrame/收口外层帧上下文。
        uint32_t managed_frame_depth = 0u;
        profile::ProfileFrameCoordinator profile_coordinator;
        profile::FrameKey active_profile_frame_key;
        profile::RenderProfileRuntime profile_runtime;
        profile::ResourceLedgerProfileAdapter resource_profile_adapter;
        profile::ProfileFrameStore profile_store;
        ValueArray<profile::FrameKey> pending_profile_gpu_keys;
        profile::ProfilePolicy active_profile_policy;
        void PublishGpuProfileFrames();
        void PublishCpuProfileFrame(const profile::FrameKey &key);
        /// Per nesting level record-closure failure flag. Once set, the frame
        /// is aborted instead of submitting a partially recorded command buffer.
        ValueArray<uint8_t> managed_record_failure_stack_;
        /// P3：嵌套帧令牌栈——Begin 压入外层令牌，End 弹栈恢复，保证作用域配对。
        ValueArray<uint64_t> snapshot_token_stack;
        /// 上一次冻结失败的稳定原因；只在原因变化时告警，避免逐帧刷屏。
        FixedPathValidation last_fixed_path_invalid_status = FixedPathValidation::Ok;
        /// Production outer-frame observation authority (independent of debug
        /// capture switches). Inherited by nested CSM/card/offscreen passes.
        ObserverViewSnapshot observer_view_snapshot_{};
        uint64_t observer_epoch_counter_ = 0u;
        /// Monotonic logical outer-frame identity. Incremented only on 0->1
        /// managed-frame entry so nested CSM/offscreen RenderTo passes keep the
        /// same outer frame identity.
        uint64_t outer_frame_epoch_ = 0u;
        bool observer_snapshot_viewport_changed_ = false;
        bool impostor_demand_live_enabled_ = false;
        void FreezeObserverViewSnapshot();
        void ValidateObserverViewSnapshot();

        /// Begin 提前退出收口：最外层中止已 PrepareFrame 的外层帧上下文；递减嵌套深度。
        void AbortPreparedFrame();
        /// End 收口：弹栈恢复外层令牌、递减深度；最外层按成功/失败收口外层帧上下文。
        void FinishManagedFrame(bool success);

        /// 按当前主渲染目标同步退休时钟绑定；target/null 变化时统一清除或重绑，避免缓存旧队列。
        void BindRetirementClockQueue(::hgl::render::vulkan::IRenderTarget *target);

        /// 帧边界冻结点：读取当前目标事实并校验/写入 fixed_path_snapshot。
        /// 校验失败时保留上一帧快照语义并记录稳定原因，不静默改配置。
        void FreezeFixedPathSnapshot();
        /// 由当前上下文目标构造固定路径目标事实（无目标时 available=false）。
        FixedPathTargetFacts BuildFixedPathTargetFacts() const;
        mutable AdaptivePhaseGraphCache adaptive_phase_graph_cache;

    public:
        explicit WorldRenderRunner(ECSContext *ctx = nullptr);
        ~WorldRenderRunner();

        uint32_t GetFrameIndex() const { return frame_index; }
        void SetFrameIndex(uint32_t index) { frame_index = index; }
        uint64_t GetRenderDiagnosticWorldID() const { return render_diagnostic_world_id; }
        /// P3：本帧捕获代次（独立 ShadowCull 等嵌套作用域复用同一 epoch 关联）。
        uint64_t GetCaptureEpochID() const { return capture_epoch_id; }
        profile::ProfileFrameStore &GetProfileFrameStore() { return profile_store; }
        const profile::ProfileFrameStore &GetProfileFrameStore() const { return profile_store; }
        const ObserverViewSnapshot &GetObserverViewSnapshot() const { return observer_view_snapshot_; }
        bool WasObserverViewportChanged() const { return observer_snapshot_viewport_changed_; }
        uint64_t GetOuterFrameEpoch() const { return outer_frame_epoch_; }
        /// Opt-in live on-demand producer wiring. Default off (diagnostic only).
        void SetImpostorDemandLiveEnabled(bool enabled) { impostor_demand_live_enabled_ = enabled; }
        bool IsImpostorDemandLiveEnabled() const { return impostor_demand_live_enabled_; }

        void SetSubmitWaits(const ::hgl::render::vulkan::SemaphoreSubmit *waits, uint32_t count)
        { lane_waits.SetSubmitWaits(waits, count); }
        void AddFrameLaneWait(::hgl::render::vulkan::Semaphore *lane, uint64_t value)
        { lane_waits.AddFrameLaneWait(lane, value); }
        void SetSubmitWaitsFromFrameLanes() { lane_waits.SetSubmitWaitsFromFrameLanes(); }
        void ClearFrameLaneWaits() { lane_waits.ClearFrameLaneWaits(); }
        uint32_t GetFrameLaneWaitCount() const { return lane_waits.GetFrameLaneWaitCount(); }
        const ::hgl::render::vulkan::SemaphoreSubmit *TakeSubmitWaits(uint32_t &count, bool is_main_frame)
        { return lane_waits.TakeSubmitWaits(count, is_main_frame); }

        uint64_t GetRenderSubmissionSerial() const { return render_submission_serial; }
        void SetRenderSubmissionSerial(uint64_t s) { render_submission_serial = s; }

        uint64_t GetPrepareWaitIdleCalls() const { return prepare_wait_idle_calls_; }
        uint64_t GetPrepareWaitIdleNs() const { return prepare_wait_idle_ns_; }
        void ResetPrepareWaitIdleStats() { prepare_wait_idle_calls_ = 0; prepare_wait_idle_ns_ = 0; }
        /// 帧计数（record 阶段推进，先于 RenderSubmit）：**非 GPU 完成凭据**。
        /// 禁止用于行退休/回收基准——用 WorldRenderEnvironment/WorldRenderData::
        /// GetGraphicsSubmitSerial()（成功提交数口径，R3-G）。

        ::hgl::render::vulkan::RenderCmdBuffer *GetCurrentRenderCmd() const { return current_render_cmd; }
        void SetCurrentRenderCmd(::hgl::render::vulkan::RenderCmdBuffer *cmd) { current_render_cmd = cmd; }

        RenderPassScopeState &PassScope() { return pass_scope; }
        const RenderPassScopeState &PassScope() const { return pass_scope; }

        RenderFrameCache &FrameCache() { return render_frame_cache; }
        const RenderFrameCache &FrameCache() const { return render_frame_cache; }

        MainFrameTopologyState &GetMainFrameTopology() { return main_frame_topology; }
        const MainFrameTopologyState &GetMainFrameTopology() const { return main_frame_topology; }

        AdaptivePhaseGraphCache &GetAdaptivePhaseGraphCache() const { return adaptive_phase_graph_cache; }
        void MarkSceneStructureDirty() const { adaptive_phase_graph_cache.MarkDirty(); }
        void InvalidateCullHistory();

        void SetScenePipelineMode(ScenePipelineMode mode);
        ScenePipelineMode GetScenePipelineMode() const { return scene_pipeline_mode; }

        /// 固定路径可选步骤开关（只写 pending 值；本帧生效内容由 `GetFixedPathSnapshot()` 给出）。
        void SetFixedPathOptions(const FixedPathOptions &options);
        const FixedPathOptions &GetFixedPathOptions() const { return pending_fixed_path_options; }

        /// 本帧冻结快照：帧内所有路径判断、资源选择与证据只读此值。
        const FixedPathSnapshot &GetFixedPathSnapshot() const { return fixed_path_snapshot; }
        /// 有冻结快照时返回快照模式，否则返回 pending 模式（非托管帧的兼容路径）。
        ScenePipelineMode GetEffectiveScenePipelineMode() const
        { return fixed_path_snapshot.frozen ? fixed_path_snapshot.mode : scene_pipeline_mode; }
        bool IsEffectiveTestMRTMode() const
        { return GetEffectiveScenePipelineMode() == ScenePipelineMode::TestMRT; }
        /// 冻结时刻的组合校验状态；`Ok` 才允许走固定序列。
        FixedPathValidation GetFixedPathValidationStatus() const
        { return fixed_path_snapshot.status; }
        /// 上一次固定序列真实执行的步骤下标（与 `TestMRTStep` 数组下标对应）。
        const ValueArray<uint32_t> &GetLastTestMRTStepOrder() const { return test_mrt_executed_steps; }

        bool IsMainFrameTopologyPass() const
        { return !pass_scope.IsShadowPass() && pass_scope.GetMobilityFilter() < 0; }

        RenderSystemCore *GetRenderCore() const { return const_cast<RenderSystemCore *>((const RenderSystemCore *)render_core); }
        bool EnsureRenderCoreInitialized();
        void ResetRenderCore() { render_core = nullptr; }

        void ClearFrameCache();
        void ClearMaterialBatches();
        void Shutdown();

        // ── 渲染事件与响应 ──
        void OnSwapchainTargetChanged(::hgl::render::vulkan::IRenderTarget *target);
        void OnRenderTargetResized(::hgl::render::vulkan::IRenderTarget *target, uint32 width, uint32 height);
        void OnResize(const VkExtent2D &extent);

        // ── 渲染能力与预处理 ──
        bool HasPendingRenderableResources() const;
        void ExecuteScenePrePassWorkflow(float deltaTime);

        // ── 托管渲染帧执行 ──
        bool BeginManagedRenderFrame(float deltaTime, bool need_swapchain_acquire = true, const ::hgl::render::vulkan::RenderPassOptions *options = nullptr);
        bool EndManagedRenderFrame(float deltaTime);

        /// R3-D（§4.6）：把 `FramePassScheduler` 本帧声明的 texture use 建议性并入交换链
        /// 帧主事务。仅在事务仍 Recording 时有效；离屏目标不参与（其事务由 R3-C 覆盖）。
        /// 拒绝只记账，绝不阻塞出帧。
        void MergeSchedulerAdvisoryLeases();

        void RecordPreparedRenderPhaseRange(ExecutionPhase minPhase, ExecutionPhase maxPhase, float deltaTime, bool submit_transforms = true, const char *log_prefix = nullptr);
        /// Marks the current managed frame as failed after a draw was promised.
        /// The recorder stops further systems and EndManagedRenderFrame discards
        /// the frame instead of submitting a missing-proxy combination.
        void NoteManagedGraphicsRecordFailure(const char *reason);
        bool HasManagedGraphicsRecordFailure() const;
        bool RenderDrawOnly(::hgl::render::vulkan::RenderCmdBuffer *cmd, float deltaTime);
        bool ExecuteScheduledGraphicsPass(const char *name,
                                          FramePassScheduler::GraphicsRecordFn record,
                                          void *user_data);
        bool ExecuteScheduledMainFrame(
            const char *name,
            FramePassScheduler::GraphicsRecordFn record,
            void *user_data,
            float delta_time);
        bool ExecuteScheduledTwoPhaseMainFrame(float delta_time);

        /// 固定 MRT 测试路径的一步：引擎决定顺序与同步，调用方只提供录制内容。
        struct TestMRTStep
        {
            FixedPathStepDesc                 desc;
            ::hgl::render::vulkan::IRenderTarget             *target = nullptr;   // null = 当前帧目标
            const ::hgl::render::vulkan::RenderPassOptions   *options = nullptr;  // null = frame_render_options
            FramePassScheduler::GraphicsRecordFn record = nullptr;
            void                             *user_data = nullptr;

            /**
             * 批次 C1：本步的**真实资源使用声明**（调用方持有，引擎不复制也不接管生命周期）。
             *
             * 生产者必须声明写、消费者必须声明读，序列的同步边因此建立在真实纹理上；
             * 缺失或不可解析的声明会让整条序列在**发出任何 GPU 命令之前**被拒绝
             * （`FixedPathValidation::StepUseMissing` / `ProducerUseMissing` / `ConsumerUseMissing`）。
             */
            const FixedPathStepUse           *uses = nullptr;
            uint32_t                          use_count = 0u;
        };

        /**
         * 按冻结快照执行固定 MRT 序列。
         *
         * 顺序由 `PlanFixedPathSteps()` 依据快照给出，调用方传入的数组顺序不被信任；
         * 快照缺失、校验失败或规划失败时**零 GPU 命令**返回 false（不静默回退）。
         */
        bool ExecuteScheduledTestMRTPath(const TestMRTStep *steps,
                                         uint32_t step_count,
                                         float delta_time);


        // ── 离屏渲染与主渲染入口 ──
        bool RenderTo(const TargetPassRequest &req);
        bool RenderTo(::hgl::render::vulkan::IRenderTarget *rt, const hgl::Color4f &clear, float deltaTime, CullMode cull_mode = CullMode::Inherit);

        // ── 阶段细节执行 ──
        void RenderPreBeginFrame(float deltaTime);
        void RenderSwapchainNextImage(float deltaTime);
        bool AcquireSwapchainImage(float deltaTime);
        void SyncRenderTargetViewportToExtent();
        void RenderBufferCommit(float deltaTime);
        void RenderBufferUpload(float deltaTime);
        void RenderFrameSync(float deltaTime);
        void PrepareRenderPassSetup(uint32_t frameIndex, float deltaTime);
        /// S3：shadow 通道开启时，按本帧计划与实际屏障输出覆盖表（只读诊断）。
        void EmitShadowCoverageTable();
        void RenderSubmit(float deltaTime);
        /// R3：`queue_submit`（可选）输出本帧**队列提交**真实结果，与综合帧返回值
        /// （含 present / 交换链重建）分离；拿不到事实来源时为 `Unknown`。
        bool SubmitFrameToRenderTarget(float deltaTime,
                                       ::hgl::render::vulkan::SyncSubmitStatus *queue_submit = nullptr);
        bool RecreateSwapchainIfNeeded();

        /**
         * @brief R5-d 引入的帧末退休推进泵（提交之后、下一帧之前）；S1 起改为 fail-closed。
         *
         * 做两件事：
         * 1. 把主图形队列绑到几何注册器上（幂等，仅赋值不解引用）——这是给 S3 的接线预留，
         *    **不再**因为「拿到了队列」就解除单资产卸载门禁；
         * 2. `PumpGeometryRetirement(记录预算)` 推进阶段。运行期水印默认不采信
         *    （`GeometryAssetRegistry::IsBoundedRetireEvidenceActive` 为 false ⇒ 水印按 0 处理），
         *    所以只有「本就无池资源」的记录能即时完成，其余保持 pin。
         *
         * 原先的第 3 步 `CollectRetiredRowPools(提交水印, 行预算)` 已移除：提交计数证明不了
         * GPU 静默（不覆盖已录制未提交的命令，各 `Queue` wrapper 还各自一套序号域），
         * 而回收会清零行内容并把行号放回可分配集。到期行改由关闭静默点的
         * `CollectRetiredRowPools(UINT64_MAX)` 统一回收，对外表现为 leak_and_report。
         *
         * 预算把突发成本摊到多帧：到上限就停，剩下的下一帧继续（计入 `GetRetireBudgetHits()`，
         * 因此「在分摊」和「卡住」在日志里能分辨）。
         *
         * 为什么仍放在提交之后：本帧 draw 已经录进命令缓冲并交出去，此后 CPU 侧不再为该
         * 几何体发新引用，推进阶段一的成本不会插进 draw 中间。
         */
        void PumpRetirementAfterSubmit();

        // ── 系统更新与调度 ──
        void RunRenderPhaseUpdates(ExecutionPhase phase, float deltaTime);
        void RunRenderPhaseUpdates(ExecutionPhase minPhase, ExecutionPhase maxPhase, float deltaTime);
        void RunSystemUpdate(System *system, float deltaTime);
        void RunRenderSystemsInRange(
            ExecutionPhase minPhase,
            ExecutionPhase maxPhase,
            float deltaTime,
            System *override_system = nullptr,
            RenderSystemOverrideFn override_fn = nullptr,
            void *override_user_data = nullptr);
    };
} // namespace hgl::ecs
