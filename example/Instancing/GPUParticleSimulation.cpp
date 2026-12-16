// GPUParticleSimulation —— GPU-first 粒子生命周期与基础积分的实机数值验证示例。
// 运行 30 步 GPU compute（Spawn/Update/Compact），与 CPU 参考实现按 stable_id 对拍。
// 仅验证计算与同步；渲染展示由后续工作包承担。
#include<hgl/app/WorkManager.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/log/Log.h>
#include "../Shared/ExampleAppBase.h"
#include<cmath>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::scene;
using namespace hgl::scene::particle;

class GPUParticleSimulationApp final : public ulre_example::ExampleAppBase
{
    GPUParticleSimulation gpu;
    ParticleSimulationCPU cpu;
    static constexpr uint32_t kCapacity = 64u;

    static ParticleModulePlan MakePlan()
    {
        ParticleModulePlan plan;
        ParticleModuleDesc gravity = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
        gravity.params[0] = 0.0f;
        gravity.params[1] = 0.0f;
        gravity.params[2] = -9.8f;
        plan.Append(gravity);
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
        return plan;
    }

public:
    GPUParticleSimulationApp()
    {
        ulre_example::ExampleConfig cfg;
        cfg.env_prefix = "GPSIM";
        cfg.selfcheck_frame = 2u;
        cfg.dump_frame = 2u;
        SetupExampleConfig(cfg);
        if (example_perf_frames == 0u)
            example_perf_frames = 4u;
    }

    ~GPUParticleSimulationApp() override
    {
        gpu.Shutdown();
    }

    bool OnInit() override
    {
        if (!cpu.Initialize(kCapacity))
            return false;
        GraphicsContext *gc = GetGraphicsContext();
        if (!gc || !gpu.Initialize(gc, kCapacity, 2u))
        {
            GLogError(u8"[GPUParticleSim] GPU 初始化失败");
            return false;
        }

        const ParticleModulePlan plan = MakePlan();
        constexpr float dt = 0.05f;
        bool any_dead = false;
        for (uint32_t step = 0u; step < 100u; ++step)
        {
            // Step 1 intentionally requests more than capacity to exercise overflow.
            const uint32_t spawn = step == 0u ? 32u : (step == 1u ? 40u : ((step % 5u) == 0u ? 3u : 0u));
            if (!cpu.Step(dt, spawn, step, plan) || !gpu.Step(dt, spawn, step, plan))
            {
                GLogError(u8"[GPUParticleSim] step %u 执行失败", step);
                return false;
            }
            if (cpu.GetControl().dead_count > 0u)
                any_dead = true;
        }
        GLogInfo(u8"[GPUParticleSim] 100 步内发生死亡回收: %s", any_dead ? "yes" : "no");
        if (!any_dead)
        {
            GLogError(u8"[GPUParticleSim] 测试未覆盖死亡/Compact 路径");
            return false;
        }

        ValueArray<ParticleState> gpu_states;
        ParticleSimulationControl gpu_control{};
        if (!gpu.Readback(gpu_states, gpu_control))
            return false;

        const ParticleSimulationControl &cpu_control = cpu.GetControl();
        uint32_t indirect[3] = { 0u, 0u, 0u };
        if (!gpu.ReadbackIndirect(indirect))
            return false;

        GLogInfo(u8"[GPUParticleSim] active cpu=%u gpu=%u overflow cpu=%u gpu=%u dead=%u indirect={%u,%u,%u}",
                 cpu_control.active_count, gpu_control.active_count,
                 cpu_control.overflow_count, gpu_control.overflow_count,
                 gpu_control.dead_count, indirect[0], indirect[1], indirect[2]);

        if (gpu_control.active_count != cpu_control.active_count
         || gpu_control.overflow_count != cpu_control.overflow_count
         || gpu_control.dead_count != cpu_control.dead_count
         || gpu_control.spawn_base != cpu_control.spawn_base
         || indirect[0] != 2u || indirect[1] != gpu_control.active_count || indirect[2] != 1u
         || gpu_states.GetCount() != static_cast<int>(gpu_control.active_count))
        {
            GLogError(u8"[GPUParticleSim] 控制统计与 CPU 参考不一致");
            return false;
        }

        float max_pos_diff = 0.0f;
        float max_vel_diff = 0.0f;
        float max_age_diff = 0.0f;
        float max_rot_diff = 0.0f;
        const ParticleState *cpu_states = cpu.GetStates();
        for (uint32_t i = 0u; i < gpu_control.active_count; ++i)
        {
            const ParticleState &c = cpu_states[i];
            const ParticleState &g = gpu_states[i];
            if (c.stable_id != g.stable_id || c.texture_layer != g.texture_layer)
            {
                GLogError(u8"[GPUParticleSim] 身份/图层不一致 index=%u cpu_id=%u gpu_id=%u",
                          i, c.stable_id, g.stable_id);
                return false;
            }
            for (int k = 0; k < 3; ++k)
            {
                max_pos_diff = (c.position[k] > g.position[k])
                             ? ((c.position[k] - g.position[k] > max_pos_diff) ? c.position[k] - g.position[k] : max_pos_diff)
                             : ((g.position[k] - c.position[k] > max_pos_diff) ? g.position[k] - c.position[k] : max_pos_diff);
                max_vel_diff = (c.velocity[k] > g.velocity[k])
                             ? ((c.velocity[k] - g.velocity[k] > max_vel_diff) ? c.velocity[k] - g.velocity[k] : max_vel_diff)
                             : ((g.velocity[k] - c.velocity[k] > max_vel_diff) ? g.velocity[k] - c.velocity[k] : max_vel_diff);
            }
            const float ad = std::abs(c.age - g.age);
            if (ad > max_age_diff) max_age_diff = ad;
            for (int k = 0; k < 4; ++k)
            {
                const float rd = std::abs(c.rotation[k] - g.rotation[k]);
                if (rd > max_rot_diff) max_rot_diff = rd;
            }
        }
        GLogInfo(u8"[GPUParticleSim] parity max_pos=%.7f max_vel=%.7f max_age=%.7f max_rot=%.7f",
                 max_pos_diff, max_vel_diff, max_age_diff, max_rot_diff);
        if (max_pos_diff > 2e-4f || max_vel_diff > 2e-4f || max_age_diff > 2e-4f
         || max_rot_diff > 5e-4f)
        {
            GLogError(u8"[GPUParticleSim] 数值与 CPU 参考超出容差");
            return false;
        }
        GLogInfo(u8"[GPUParticleSim] GPU 生命周期与积分对拍通过");
        return true;
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUParticleSimulationApp>(
        OS_TEXT("GPU Particle Simulation Lifecycle Probe"), argc, argv, 640, 360);
}
