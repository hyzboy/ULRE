#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineBase.h>
#include<hgl/ecs/render/FamilyPresentationFacts.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/type/String.h>
#include<hgl/render/vulkan/VkFwd.h>

#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;
}

namespace hgl::scene::particle
{
    class GPUParticleSimulation;
}

namespace hgl::ecs
{
    /// 首版 GPU 粒子直连的显式状态；不支持组合必须可见地拒绝而不是静默换路径。
    enum class ParticleRenderStatus : uint8_t
    {
        Ok = 0,
        NoSource,
        ProducerNotInitialized,
        DeviceMismatch,
        UnsupportedDispatch,
        PipelineUnavailable,
        NoColorPass
    };

    struct ParticleRenderStats
    {
        bool bound = false;
        bool source_ready = false;
        uint32_t capacity = 0u;
        uint32_t groups_x = 0u;
        uint64_t draw_submitted = 0u;
        ParticleRenderStatus last_status = ParticleRenderStatus::NoSource;
    };

    const char *GetParticleRenderStatusName(ParticleRenderStatus status) noexcept;

    /**
     * GPU 粒子直连最小管线（阶段三首版）。
     *
     * 直接消费 GPUParticleSimulation 的紧凑 ParticleState（state A）与 GPU 生成的
     * 间接命令，不读回 CPU、不经过 InstanceBatch、不依赖 CPU 行数或空批判断。
     * 使用独立 ParticleQuad 网格着色器模式（4 线程/工作组展开 1 个 quad），颜色与
     * alpha 直接来自粒子状态；仅支持 groups_x == 1、不透明（无混合/无透明排序）、
     * 无纹理采样、不参与阴影/GPU 剔除。沿用 Step 在同一队列的 fence 等待与显式屏障。
     *
     * 生产者生命周期：BindSimulation 不取得所有权；Simulation::Shutdown 之前必须
     * UnbindSimulation（或先 Shutdown 本管线）。模拟停止 Step 时继续绘制最后有效状态。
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
        void RunBuild() override {}
        void Render(hgl::render::vulkan::RenderCmdBuffer *cmd) override;
        void Shutdown() override;

        /// 绑定生产者；返回 false 仅表示参数为空/世界无效。组合合法性在 Render 中判定并统计。
        bool BindSimulation(scene::particle::GPUParticleSimulation *simulation);
        void UnbindSimulation();

        bool GetStats(ParticleRenderStats &out) const;
        bool GetPresentationFacts(presentation::FamilyPresentationFacts &out) const;
        bool IsShutdownDeferred() const { return shutdown_deferred_; }

        /// 测试专用：用可控设备上限验证单次间接派发限制，不读回粒子活跃数。
        void SetMeshDispatchLimitsForTesting(uint32_t x, uint32_t y, uint32_t z, uint32_t total);
        void ClearMeshDispatchLimitsForTesting();

    private:
        bool testing_dispatch_limits_ = false;
        uint32_t testing_limit_x_ = 0u;
        uint32_t testing_limit_y_ = 0u;
        uint32_t testing_limit_z_ = 0u;
        uint32_t testing_limit_total_ = 0u;

        ECSContext *context_ = nullptr;
        scene::particle::GPUParticleSimulation *simulation_ = nullptr;
        ::hgl::render::vulkan::Device *device_ = nullptr;
        bool initialized_ = false;
        bool shutdown_deferred_ = false;
        ::hgl::render::vulkan::ShaderProgram *material_ = nullptr;
        ::hgl::render::vulkan::Pipeline *pipeline_ = nullptr;
        ::hgl::render::vulkan::RenderPass *pipeline_render_pass_ = nullptr;
        PipelineHandle pipeline_handle_{};
        ::hgl::mtl::MaterialPipelineConfig pipeline_config_{};
        ParticleRenderStats stats_{};

        bool Initialize();
        bool EnsurePipeline(::hgl::render::vulkan::RenderPass *active_pass);
    };
}
