// GPUInstanceDynamicParticles —— GPU compute 粒子模拟 + 通用实例管线动态渲染演示。
// 每步在 GPU 上 Spawn/Update/Compact（含基础影响器与 AgeCurves），读回当前状态后
// 写入 InstanceBatch 动态 ring 并用 VelocityAligned+FixedPixelSize 绘制。
// 注：此处读回是当前阶段 GPU 模拟到通用实例渲染的桥接路径；直接间接绘制集成在后续工作包。
#include<hgl/app/WorkManager.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/render/InstanceTransformMath.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/color/Color.h>
#include<hgl/log/Log.h>
#include "../Shared/ExampleAppBase.h"
#include<glm/glm.hpp>
#include<cmath>
#include<cstdlib>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::graph;
using namespace hgl::vk;
using namespace hgl::scene;
using namespace hgl::scene::particle;
using namespace hgl::ecs;

class GPUInstanceDynamicParticlesApp final : public ulre_example::ExampleAppBase
{
    ECSContext *ecs_context = nullptr;
    InstanceRenderPipeline *pipeline = nullptr;
    uint32_t batch_index = UINT32_MAX;
    GPUParticleSimulation simulation;
    ValueArray<ParticleState> states;
    uint32_t sim_step = 0u;
    bool sim_ok = false;
    uint32_t last_active = 0u;
    uint32_t last_overflow = 0u;
    uint32_t last_dead = 0u;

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
        simulation.Shutdown();
    }

    bool OnInit() override
    {
        SetClearColor(Color4f(0.04f, 0.06f, 0.10f, 1.0f));
        ecs_context = GetECSContext();
        if (!ecs_context || !InitCamera())
            return false;

        pipeline = dynamic_cast<InstanceRenderPipeline *>(
            ecs_context->PipelineRegistry().Get(InstanceRenderPipeline::kName));
        if (!pipeline)
        {
            GLogError(u8"[GCDP] InstanceRenderPipeline 未注册");
            return false;
        }

        GraphicsContext *gc = GetGraphicsContext();
        if (!gc || !simulation.Initialize(gc, kCapacity, 1u))
        {
            GLogError(u8"[GCDP] GPUParticleSimulation 初始化失败");
            return false;
        }

        ssbo::InstanceTransformBatchConfig config{};
        config.orientation = ssbo::InstanceOrientationMode::VelocityAligned;
        config.size = ssbo::InstanceSizeMode::FixedPixelSize;
        config.reference_extent[0] = 1.0f;
        config.reference_extent[1] = 1.0f;

        batch_index = pipeline->CreateBatch(config, kCapacity, "GPUInstanceDynamicParticles",
                                            true, InstancePrimitiveType::Square);
        if (batch_index == UINT32_MAX || !pipeline->GetBatch(batch_index))
        {
            GLogError(u8"[GCDP] 创建动态实例批次失败");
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

        ParticleSimulationControl control{};
        if (!simulation.Readback(states, control))
        {
            sim_ok = false;
            GLogError(u8"[GCDP] GPU 状态读回失败");
            return;
        }

        last_active = control.active_count;
        last_overflow = control.overflow_count;
        last_dead = control.dead_count;

        // Diagnostic readback bridge into the CPU staging ring. The simulation
        // itself stays GPU-resident and skips CPU physics.
        if (!pipeline->GetBatch(batch_index))
            return;
        pipeline->ClearBatch(batch_index);
        const uint32_t count = static_cast<uint32_t>(states.GetCount());
        for (uint32_t i = 0u; i < count && i < kCapacity; ++i)
        {
            const ParticleState &s = states[i];
            ssbo::InstanceTransformRow row{};
            row.position[0] = s.position[0];
            row.position[1] = s.position[1];
            row.position[2] = s.position[2];
            row.scale[0] = 1.0f; row.scale[1] = 1.0f; row.scale[2] = 1.0f;
            row.pixel_size[0] = s.pixel_size[0];
            row.pixel_size[1] = s.pixel_size[1];
            row.texture_layer = s.texture_layer;
            SetInstanceVelocityDirection(row, glm::vec3(s.velocity[0], s.velocity[1], s.velocity[2]));
            if (pipeline->AddBatchInstance(batch_index, row) == InstanceBatch::InvalidInstanceIndex)
                break;
        }

        if ((sim_step % 30u) == 0u)
        {
            GLogInfo(u8"[GCDP] step=%u active=%u overflow=%u dead=%u stagetexture_layer=%u",
                     sim_step, last_active, last_overflow, last_dead,
                     count > 0u ? states[0].texture_layer : 0u);
        }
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
