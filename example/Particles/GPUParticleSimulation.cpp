// GPUParticleSimulation —— GPU-first 粒子生命周期与基础积分的实机数值验证示例。
// 运行 30 步 GPU compute（Spawn/Update/Compact），与 CPU 参考实现按 stable_id 对拍。
// 仅验证计算与同步；渲染展示由后续工作包承担。
#include<hgl/app/WorkManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/log/Log.h>
#include<hgl/util/hash/FNV1a.h>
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

    static ParticleModulePlan MakeInfluencerPlan()
    {
        ParticleModulePlan plan;
        ParticleModuleDesc gravity = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
        gravity.params[2] = -2.0f;
        plan.Append(gravity);

        ParticleModuleDesc wind = MakeParticleModuleDesc(ParticleModuleKind::Wind);
        wind.params[0] = 1.5f;
        plan.Append(wind);

        ParticleModuleDesc attractor = MakeParticleModuleDesc(ParticleModuleKind::PointAttractor);
        attractor.params[0] = 0.0f; attractor.params[1] = 0.0f; attractor.params[2] = 2.0f;
        attractor.params[3] = 6.0f; attractor.params[4] = 5.0f;
        plan.Append(attractor);

        ParticleModuleDesc drag = MakeParticleModuleDesc(ParticleModuleKind::Drag);
        drag.params[0] = 0.4f;
        plan.Append(drag);

        ParticleModuleDesc vortex = MakeParticleModuleDesc(ParticleModuleKind::Vortex);
        vortex.params[2] = 2.0f; vortex.params[3] = 2.0f; vortex.params[4] = 6.0f;
        vortex.params[7] = 1.0f;
        plan.Append(vortex);

        ParticleModuleDesc curl = MakeParticleModuleDesc(ParticleModuleKind::CurlNoise);
        curl.params[0] = 1.2f; curl.params[1] = 1.0f;
        plan.Append(curl);

        ParticleModuleDesc clamp = MakeParticleModuleDesc(ParticleModuleKind::VelocityClamp);
        clamp.params[0] = 6.0f;
        plan.Append(clamp);

        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));

        ParticleModuleDesc curves = MakeParticleModuleDesc(ParticleModuleKind::AgeCurves);
        curves.params[0] = 26.0f; curves.params[1] = 26.0f;
        curves.params[2] = 8.0f;  curves.params[3] = 8.0f;
        curves.params[4] = 1.0f;  curves.params[5] = 0.2f;
        curves.params[6] = 0.0f;  curves.params[7] = 4.0f;
        plan.Append(curves);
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

        // Second scenario exercises all supported influencers in one deterministic plan.
        const ParticleModulePlan influencer_plan = MakeInfluencerPlan();
        float max_influencer_pos = 0.0f;
        float max_influencer_vel = 0.0f;
        for (uint32_t step = 100u; step < 160u; ++step)
        {
            const uint32_t spawn = (step % 7u) == 0u ? 4u : 0u;
            if (!cpu.Step(dt, spawn, step, influencer_plan)
             || !gpu.Step(dt, spawn, step, influencer_plan))
            {
                GLogError(u8"[GPUParticleSim] influencer step %u 执行失败", step);
                return false;
            }
        }
        ValueArray<ParticleState> inf_gpu;
        ParticleSimulationControl inf_gpu_control{};
        if (!gpu.Readback(inf_gpu, inf_gpu_control))
            return false;
        const ParticleSimulationControl &inf_cpu_control = cpu.GetControl();
        if (inf_gpu_control.active_count != inf_cpu_control.active_count
         || inf_gpu_control.overflow_count != inf_cpu_control.overflow_count
         || inf_gpu_control.dead_count != inf_cpu_control.dead_count)
        {
            GLogError(u8"[GPUParticleSim] influencer control mismatch");
            return false;
        }
        for (uint32_t i = 0u; i < inf_gpu_control.active_count; ++i)
        {
            const ParticleState &c = cpu.GetStates()[i];
            const ParticleState &g = inf_gpu[i];
            if (c.stable_id != g.stable_id || c.texture_layer != g.texture_layer)
            {
                GLogError(u8"[GPUParticleSim] influencer id/layer mismatch index=%u", i);
                return false;
            }
            for (int k = 0; k < 3; ++k)
            {
                const float pd = std::abs(c.position[k] - g.position[k]);
                const float vd = std::abs(c.velocity[k] - g.velocity[k]);
                if (pd > max_influencer_pos) max_influencer_pos = pd;
                if (vd > max_influencer_vel) max_influencer_vel = vd;
            }
            if (std::abs(c.pixel_size[0] - g.pixel_size[0]) > 5e-4f
             || std::abs(c.pixel_size[1] - g.pixel_size[1]) > 5e-4f
             || std::abs(c.color[3] - g.color[3]) > 5e-4f
             || std::abs(c.rotation[3] - g.rotation[3]) > 5e-4f)
            {
                GLogError(u8"[GPUParticleSim] influencer curve mismatch index=%u", i);
                return false;
            }
        }
        GLogInfo(u8"[GPUParticleSim] influencer parity max_pos=%.7f max_vel=%.7f active=%u invalid=%u",
                 max_influencer_pos, max_influencer_vel, inf_gpu_control.active_count,
                 inf_gpu_control.invalid_count);
        if (max_influencer_pos > 5e-4f || max_influencer_vel > 5e-4f
         || inf_gpu_control.invalid_count != 0u)
        {
            GLogError(u8"[GPUParticleSim] influencer 数值与 CPU 参考超出容差");
            return false;
        }

        uint64 digest = hgl::hash::FNV1aInit<uint64>();
        digest = hgl::hash::FNV1aAppendBytes(digest, inf_gpu.GetData(),
                                             static_cast<size_t>(inf_gpu.GetCount()) * sizeof(ParticleState));
        digest = hgl::hash::FNV1aAppendBytes(digest, &inf_gpu_control, sizeof(inf_gpu_control));
        GLogInfo(u8"[GPUParticleSim] replay digest=%016llx active=%u overflow=%u dead=%u",
                 static_cast<unsigned long long>(digest), inf_gpu_control.active_count,
                 inf_gpu_control.overflow_count, inf_gpu_control.dead_count);
        GLogInfo(u8"[GPUParticleSim] 全部基础影响器与外观曲线对拍通过");
        return true;
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<GPUParticleSimulationApp>(
        OS_TEXT("GPU Particle Simulation Lifecycle Probe"), argc, argv, 640, 360);
}
