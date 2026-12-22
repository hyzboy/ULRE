// GPUInstanceDynamicParticles —— GPU compute 粒子模拟 + GPU 粒子直连渲染演示。
// 每步在 GPU 上 Spawn/Update/Compact（含基础影响器与 AgeCurves），渲染管线直接消费
// Compact 后的 state A 与 GPU 生成的间接命令 {1, alive, 1}；正式绘制零 CPU 读回、
// 不经过 InstanceBatch、不逐粒子重建实例。首版使用不透明固定像素速度对齐 quad。
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/app/WorkManager.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/particle/ParticleRenderPipeline.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include "../Shared/ExampleAppBase.h"
#include<glm/glm.hpp>
#include<cmath>
#include<cstdlib>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::scene;
using namespace hgl::scene::particle;
using namespace hgl::ecs;

class GPUInstanceDynamicParticlesApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    ParticleRenderPipeline *pipeline = nullptr;
    GPUParticleSimulation simulation;
    uint32_t sim_step = 0u;
    bool sim_ok = false;

    static constexpr uint32_t kCapacity = 192u;
    static constexpr float kFixedDt = 1.0f / 30.0f;

    static ParticleModulePlan MakePlan()
    {
        ParticleModulePlan plan;

        ParticleModuleDesc gravity = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
        gravity.params[2] = -1.2f;
        plan.Append(gravity);

        ParticleModuleDesc wind = MakeParticleModuleDesc(ParticleModuleKind::Wind);
        wind.params[0] = 0.25f;
        plan.Append(wind);

        ParticleModuleDesc attractor = MakeParticleModuleDesc(ParticleModuleKind::PointAttractor);
        attractor.params[2] = 1.5f;
        attractor.params[3] = 1.2f;
        attractor.params[4] = 5.0f;
        plan.Append(attractor);

        ParticleModuleDesc drag = MakeParticleModuleDesc(ParticleModuleKind::Drag);
        drag.params[0] = 0.15f;
        plan.Append(drag);

        ParticleModuleDesc vortex = MakeParticleModuleDesc(ParticleModuleKind::Vortex);
        vortex.params[2] = 1.5f;
        vortex.params[3] = 0.8f;
        vortex.params[4] = 6.0f;
        vortex.params[7] = 1.0f;
        plan.Append(vortex);

        ParticleModuleDesc curl = MakeParticleModuleDesc(ParticleModuleKind::CurlNoise);
        curl.params[0] = 1.0f;
        curl.params[1] = 0.7f;
        plan.Append(curl);

        ParticleModuleDesc clamp = MakeParticleModuleDesc(ParticleModuleKind::VelocityClamp);
        clamp.params[0] = 3.0f;
        clamp.params[1] = 0.05f;
        plan.Append(clamp);

        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));

        ParticleModuleDesc curves = MakeParticleModuleDesc(ParticleModuleKind::AgeCurves);
        curves.params[0] = 28.0f; curves.params[1] = 28.0f;
        curves.params[2] = 8.0f;  curves.params[3] = 8.0f;
        curves.params[4] = 1.0f;  curves.params[5] = 0.25f;
        curves.params[6] = 0.0f;  curves.params[7] = 4.0f;
        plan.Append(curves);
        return plan;
    }

    bool InitCamera()
    {
        if (!ecs_context || !ecs_context->EnsureCameraSystem())
            return false;

        Entity *camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        auto *camera = ecs_context->GetOrCreateCamera(camera_entity);
        camera->control_mode = CameraControlMode::Free;
        camera->custom_matrices = true;
        camera->position = math::Vector3f(0.0f, 14.0f, 6.0f);
        camera->forward = math::Vector3f(0.0f, -1.0f, -0.35f);
        camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        camera->custom_view = math::LookAtMatrix(camera->position,
                                                  math::Vector3f(0.0f, 0.0f, 1.5f),
                                                  camera->world_up);
        camera->custom_projection = math::PerspectiveMatrix(glm::radians(55.0f),
                                                             1600.0f / 800.0f, 0.1f, 100.0f);
        camera->is_main_camera = true;
        camera->viewport_info = GetViewportInfo();
        camera->matrix_dirty = true;
        return true;
    }

public:
    GPUInstanceDynamicParticlesApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "GCDP";
        cfg.selfcheck_frame = 20u;
        cfg.dump_frame = 20u;
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u)
            example_perf_frames = 90u;
    }

    ~GPUInstanceDynamicParticlesApp() override
    {
        // 生产者资源的只读视图必须先于 Simulation::Shutdown 解绑。
        if (pipeline)
            pipeline->UnbindSimulation();
        simulation.Shutdown();
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.04f, 0.06f, 0.10f, 1.0f));
        ecs_context = GetECSContext();
        if (!ecs_context || !InitCamera())
            return false;

        pipeline = dynamic_cast<ParticleRenderPipeline *>(
            ecs_context->PipelineRegistry().Get(ParticleRenderPipeline::kName));
        if (!pipeline)
        {
            GLogError(u8"[GCDP] ParticleRenderPipeline 未注册");
            return false;
        }

        GraphicsContext *gc = GetGraphicsContext();
        if (!gc || !simulation.Initialize(gc, kCapacity, 1u))
        {
            GLogError(u8"[GCDP] GPUParticleSimulation 初始化失败");
            return false;
        }

        if (!pipeline->BindSimulation(&simulation))
        {
            GLogError(u8"[GCDP] ParticleRenderPipeline 绑定粒子源失败");
            return false;
        }
        sim_ok = true;
        return true;
    }

    void OnPreTick(double delta_time) override
    {
        (void)delta_time;
        if (!sim_ok || !pipeline)
            return;

        const ParticleModulePlan plan = MakePlan();
        const uint32_t spawn = sim_step == 0u ? 96u : 2u;
        if (!simulation.Step(kFixedDt, spawn, sim_step, plan))
        {
            sim_ok = false;
            GLogError(u8"[GCDP] GPU 模拟步 %u 失败", sim_step);
            return;
        }
        ++sim_step;

        // 正式绘制直接由 ParticleRenderPipeline 消费 GPU 状态与间接命令；
        // CPU 不读回活跃数，不维护实例行副本。
        if ((sim_step % 30u) == 0u)
            GLogInfo(u8"[GCDP] step=%u (GPU-resident direct particle render)", sim_step);
    }

    void OnTick(double delta_time) override
    {
        (void)delta_time;
        if (!sim_ok)
        {
            GLogError(u8"[GCDP] 模拟失败，提前退出");
        }
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUInstanceDynamicParticlesApp>(
        OS_TEXT("GPU Dynamic Instance Particles"), argc, argv, 1280, 720);
}
