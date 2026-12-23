#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/ecs/core/WorldRetirementQueue.h>
#include<hgl/ecs/render/FamilyPresentationFacts.h>
#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/ecs/components/ParticleEmitterComponent.h>
#include<hgl/ecs/support/particle/ParticleEmitterScheduler.h>
#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/Smart.h>
#include<hgl/render/vulkan/VkFwd.h>

#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;
}

namespace hgl::ecs
{
    struct ParticleRetiredTracker
    {
        uint32_t pending = 0u;
        uint64_t completed = 0u;
        ValueArray<ComponentRow::Identity> identities;
    };

    /// Self-contained GPU particle retirement: the payload owns the simulation
    /// and tracker; it never depends on the pipeline object still existing.
    class ParticleRetiredTask final : public WorldRetirementPayload
    {
    public:
        ParticleRetiredTask(ECSContext *context,
                            const hgl::SharedPtr<ParticleRetiredTracker> &tracker,
                            const ComponentRow::Identity &identity,
                            const bool drawn,
                            const uint64_t graphics_ready_epoch);

        bool Ready() const override;
        void Execute() override;

    private:
        ECSContext *context = nullptr;
        hgl::SharedPtr<ParticleRetiredTracker> tracker;
        ComponentRow::Identity identity;
        AutoDelete<scene::particle::GPUParticleSimulation> simulation;
        bool drawn = false;
        uint64_t graphics_ready_epoch = 0u;

        friend class ParticleRenderPipeline;
    };

    /// 首版 GPU 粒子直连的显式状态；不支持组合必须可见地拒绝而不是静默换路径。
    enum class ParticleRenderStatus : uint8_t
    {
        Ok = 0,
        NoSource,
        ProducerNotInitialized,
        DeviceMismatch,
        UnsupportedDispatch,
        PipelineUnavailable,
        NoColorPass,
        InvalidConfig,
        SimulationFailed
    };

    struct ParticleRenderStats
    {
        bool bound = false;
        bool source_ready = false;
        uint32_t capacity = 0u;
        uint32_t groups_x = 0u;
        uint64_t draw_submitted = 0u;
        ParticleRenderStatus last_status = ParticleRenderStatus::NoSource;

        uint32_t published_emitters = 0u;
        uint32_t drawn_emitters = 0u;
        uint32_t retired_pending = 0u;
        uint64_t retired_completed = 0u;
        uint64_t tick_count = 0u;
        uint64_t steps_submitted = 0u;
    };

    struct ParticleEmitterRecordStats
    {
        bool exists = false;
        bool published = false;
        bool drawable = false;
        bool paused = false;
        bool retired = false;
        uint32_t capacity = 0u;
        uint32_t groups_x = 0u;
        uint32_t published_revision = 0u;
        uint32_t next_step_id = 0u;
        uint32_t last_tick_substeps = 0u;
        uint32_t last_tick_spawn = 0u;
        uint64_t ticks = 0u;
        uint64_t total_steps = 0u;
        uint64_t total_spawned = 0u;
        uint64_t draw_submitted = 0u;
        double accumulated_time = 0.0;
        ParticleEmitterStatus status = ParticleEmitterStatus::Pending;
    };

    const char *GetParticleRenderStatusName(ParticleRenderStatus status) noexcept;

    /**
     * 正式 GPU 粒子发射器管线。
     *
     * 世界 Tick 由 ParticleSimulationSystem 驱动 AdvanceWorldTick：每个组件身份持有独立
     * GPUParticleSimulation 与累积调度记录；固定步子序列在同一 compute 命令缓冲中异步提交，
     * 不逐发射器 WaitIdle/同步等待。RenderBuild 只同步组件发布/退休，不推进模拟，
     * 因此多视图重复 RenderTo 不会重复模拟。
     *
     * 直接消费每个发射器的紧凑 ParticleState（state A）与 GPU 生成的间接命令，
     * 不读回 CPU、不经过 InstanceBatch、不引入逐粒子 Entity。仅支持 groups_x == 1、
     * 不透明固定像素、无纹理采样、不参与阴影/GPU 剔除。
     *
     * 禁用或组件身份失效（替换/卸载/销毁）时立即撤发布，并把 GPU 模拟器交给世界退休队列；
     * 队列在自身提交与相关图形提交都已有完成证据后释放资源。
     */
    class ParticleRenderPipeline final : public RenderPipelineBase
    {
    public:

        static const AnsiString kName;

        explicit ParticleRenderPipeline(ECSContext *context);
        ~ParticleRenderPipeline() override;

        const AnsiString &GetName() const override { return kName; }
        ECSContext *GetWorld() const override { return context_; }

        bool PrepareFrame() override { return true; }
        void RunCollect() override {}
        void RunBuild() override;
        void Render(hgl::render::vulkan::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        /// 世界 Tick 推进所有已发布发射器（每个发射器独立累积时间/步号/子步计划）。
        void AdvanceWorldTick(float delta_time);

        bool GetStats(ParticleRenderStats &out) const;
        bool GetEmitterStats(const ComponentRow::Identity &identity, ParticleEmitterRecordStats &out) const;
        bool GetEmitterStats(EntityID entity, ParticleEmitterRecordStats &out) const;
        bool GetPresentationFacts(presentation::FamilyPresentationFacts &out) const;
        bool IsShutdownDeferred() const { return shutdown_deferred_; }

        /// 诊断用：等待该发射器最近提交并读回 GPU 状态（正式绘制路径不调用）。
        bool ReadbackEmitterForDiagnostics(const ComponentRow::Identity &identity,
                                           ValueArray<scene::particle::ParticleState> &out_states,
                                           scene::particle::ParticleSimulationControl &out_control,
                                           uint32_t out_indirect[3]);

        /// 测试专用：用可控设备上限验证单次间接派发限制，不读回粒子活跃数。
        void SetMeshDispatchLimitsForTesting(uint32_t x, uint32_t y, uint32_t z, uint32_t total);
        void ClearMeshDispatchLimitsForTesting();

    private:
        struct EmitterRecord
        {
            ComponentRow::Identity identity;
            AutoDelete<scene::particle::GPUParticleSimulation> simulation;
            uint32_t capacity = 0u;
            uint32_t groups_x = 1u;
            uint32_t published_revision = 0u;
            uint32_t draw_submitted = 0u;
            bool published = false;
            bool paused = false;
            bool was_drawn = false;
            ParticleEmitterStatus status = ParticleEmitterStatus::Pending;
        };

        bool testing_dispatch_limits_ = false;
        uint32_t testing_limit_x_ = 0u;
        uint32_t testing_limit_y_ = 0u;
        uint32_t testing_limit_z_ = 0u;
        uint32_t testing_limit_total_ = 0u;

        ECSContext *context_ = nullptr;
        ::hgl::render::vulkan::Device *device_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;
        ::hgl::render::vulkan::ShaderProgram *material_ = nullptr;
        ::hgl::render::vulkan::Pipeline *pipeline_ = nullptr;
        ::hgl::render::vulkan::RenderPass *pipeline_render_pass_ = nullptr;
        PipelineHandle pipeline_handle_{};
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};
        ParticleRenderStats stats_{};

        ManagedArray<EmitterRecord> emitters_;
        hgl::SharedPtr<ParticleRetiredTracker> retired_tracker_;
        ManagedArray<hgl::SharedPtr<WorldRetirementPayload>> local_retired_;
        ParticleEmitterScheduler scheduler_;
        uint64_t retired_completed_ = 0u;
        uint64_t tick_count_ = 0u;
        uint64_t steps_submitted_ = 0u;

        bool EnsureDevice();
        bool InitializeRenderResources();
        bool EnsurePipeline(::hgl::render::vulkan::RenderPass *active_pass);

        EmitterRecord *FindEmitter(const ComponentRow::Identity &identity);
        const EmitterRecord *FindEmitter(const ComponentRow::Identity &identity) const;
        ParticleEmitterComponent *FindCurrentComponent(const ComponentRow::Identity &identity) const;

        void SyncComponents();
        void UpdateStats();
        bool EnsureEmitterSimulation(EmitterRecord &record, const uint32_t capacity);
        void ScheduleRetirement(EmitterRecord &record);
        void PumpRetiredManual();
    };
}
