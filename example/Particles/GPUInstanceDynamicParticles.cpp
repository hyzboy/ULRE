// GPUInstanceDynamicParticles —— 正式粒子发射器组件 + 世界 Tick 模拟 + GPU 直连渲染演示。
// ParticleEmitterComponent 只保存 CPU 描述；ParticleSimulationSystem 按世界 Tick 推进，
// RenderBuild 同步组件发布，渲染管线直接消费每个发射器 Compact 后的 state A 与间接命令。
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/app/WorkManager.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/ParticleEmitterComponent.h>
#include<hgl/ecs/render/WorldDomainQuery.h>
#include<hgl/ecs/components/CameraControlMode.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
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
    Entity *emitter_entity = nullptr;
    ParticleEmitterComponent *emitter = nullptr;
    bool startup_failed = false;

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

    ~GPUInstanceDynamicParticlesApp() override = default;

    bool OnInit() override
    {
        SetClearColor(Color4f(0.04f, 0.06f, 0.10f, 1.0f));
        ecs_context = GetECSContext();
        if (!ecs_context || !InitCamera())
            return false;

        emitter_entity = ecs_context->CreateEntity<Entity>("ParticleEmitter");
        if (!emitter_entity)
        {
            GLogError(u8"[GCDP] 无法创建粒子发射器实体");
            startup_failed = true;
            return false;
        }

        emitter = emitter_entity->AddComponent<ParticleEmitterComponent>();
        if (!emitter)
        {
            GLogError(u8"[GCDP] 无法挂载 ParticleEmitterComponent");
            startup_failed = true;
            return false;
        }

        emitter->SetCapacity(kCapacity);
        emitter->SetSeed(0u);
        emitter->SetBurst(96u);
        emitter->SetRate(60.0f);
        emitter->SetFixedDt(kFixedDt);
        emitter->SetMaxSubsteps(2u);
        emitter->SetModulePlan(MakePlan());

        const DomainCapabilities caps =
            ecs_context->QueryDomainCapabilities(ComponentType::ParticleEmitter);
        if (caps.assembly != DomainAssemblyState::Assembled)
        {
            GLogError(u8"[GCDP] 粒子域未装配完成：assembly=%u group=%d pipeline=%d systems=%u/%u",
                      static_cast<uint32_t>(caps.assembly), caps.group_installed ? 1 : 0,
                      caps.pipeline_registered ? 1 : 0, caps.enabled_required_system_count,
                      caps.required_system_count);
            startup_failed = true;
            return false;
        }

        return true;
    }

    void OnTick(double double_delta_time) override
    {
        (void)double_delta_time;
        if (startup_failed || !ecs_context || !emitter)
            return;

        ParticleRenderStats stats{};
        if (!ecs_context->QueryParticleRenderStats(stats))
        {
            GLogError(u8"[GCDP] 粒子域观测不可用");
            RequestExit(1);
            return;
        }
        if (emitter->status == ParticleEmitterStatus::Failed
         || emitter->status == ParticleEmitterStatus::InvalidConfig
         || stats.last_status == ParticleRenderStatus::UnsupportedDispatch
         || stats.last_status == ParticleRenderStatus::SimulationFailed)
        {
            GLogError(u8"[GCDP] 粒子路径失败：emitter_status=%u pipeline_status=%s step=%u",
                      static_cast<uint32_t>(emitter->status),
                      GetParticleRenderStatusName(stats.last_status),
                      emitter->published_step_id);
            RequestExit(1);
            return;
        }

        if ((GetCurrentFrame() % 30u) == 0u)
            GLogInfo(u8"[GCDP] frame=%u step=%u published=%u steps_submitted=%llu (GPU-resident direct particle render)",
                     GetCurrentFrame(), emitter->published_step_id,
                     stats.published_emitters,
                     static_cast<unsigned long long>(stats.steps_submitted));
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUInstanceDynamicParticlesApp>(
        OS_TEXT("GPU Dynamic Instance Particles"), argc, argv, 1280, 720);
}
