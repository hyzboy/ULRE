#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<cmath>
#include<limits>

using namespace hgl;
using namespace hgl::scene::particle;

static int g_fail = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);      \
            ++g_fail;                                                             \
        }                                                                         \
    } while (0)

static bool Near(float a, float b, float eps = 1e-4f)
{
    return std::abs(a - b) <= eps;
}

static ParticleModulePlan MakePlan(float gravity_z = 0.0f)
{
    ParticleModulePlan plan;
    ParticleModuleDesc gravity = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
    gravity.params[0] = 0.0f;
    gravity.params[1] = 0.0f;
    gravity.params[2] = gravity_z;
    plan.Append(gravity);
    plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    return plan;
}

static void TestSpawnAndLinearIntegration()
{
    ParticleSimulationCPU sim;
    CHECK(sim.Initialize(4u));
    ParticleModulePlan plan = MakePlan(0.0f);

    CHECK(sim.Step(0.1f, 3u, 0u, plan));
    CHECK(sim.GetControl().active_count == 3u);
    CHECK(sim.GetControl().overflow_count == 0u);
    CHECK(sim.GetControl().dead_count == 0u);

    const ParticleState *s0 = sim.GetStates();
    CHECK(s0[0].stable_id == 1u && s0[1].stable_id == 2u && s0[2].stable_id == 3u);
    CHECK(Near(s0[0].age, 0.1f));
    CHECK((s0[0].state_flags & static_cast<uint32_t>(ParticleStateFlag::Alive)) != 0u);
    CHECK((s0[0].state_flags & static_cast<uint32_t>(ParticleStateFlag::JustSpawned)) == 0u);

    const ParticleState expected = MakeDefaultSpawnParticle(0u, 0u, 4u);
    CHECK(Near(s0[0].position[0], expected.position[0] + expected.velocity[0] * 0.1f));
    CHECK(Near(s0[0].position[2], expected.position[2] + expected.velocity[2] * 0.1f));
    CHECK(Near(s0[0].velocity[0], expected.velocity[0]));
}

static void TestGravityAndRotationIntegration()
{
    ParticleSimulationCPU sim;
    CHECK(sim.Initialize(2u));
    ParticleModulePlan plan = MakePlan(-10.0f);

    CHECK(sim.Step(0.2f, 1u, 0u, plan));
    const ParticleState before = sim.GetStates()[0];

    CHECK(sim.Step(0.2f, 0u, 1u, plan));
    const ParticleState after = sim.GetStates()[0];
    CHECK(Near(after.velocity[2], before.velocity[2] - 2.0f));
    CHECK(Near(after.position[2], before.position[2] + after.velocity[2] * 0.2f));
    CHECK(Near(after.age, 0.4f));

    // Angular integration rotates around +Z and preserves unit length.
    ParticleSimulationCPU rot;
    CHECK(rot.Initialize(1u));
    ParticleModulePlan spin;
    spin.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    CHECK(rot.Step(0.01f, 1u, 0u, spin));
    // Inject angular velocity directly through a small custom state simulation
    // is not exposed; verify pure identity rotation remains normalized.
    const ParticleState &rs = rot.GetStates()[0];
    const float len = std::sqrt(rs.rotation[0]*rs.rotation[0] + rs.rotation[1]*rs.rotation[1]
                              + rs.rotation[2]*rs.rotation[2] + rs.rotation[3]*rs.rotation[3]);
    CHECK(Near(len, 1.0f, 1e-4f));
}

static void TestCapacityOverflowAndDeathRecycle()
{
    ParticleSimulationCPU sim;
    CHECK(sim.Initialize(4u));
    ParticleModulePlan plan = MakePlan(0.0f);

    CHECK(sim.Step(0.05f, 3u, 0u, plan));
    CHECK(sim.Step(0.05f, 2u, 1u, plan));
    CHECK(sim.GetControl().active_count <= 4u);
    CHECK(sim.GetControl().overflow_count == 1u);
    CHECK(sim.GetControl().active_count == 4u);

    // Advance with large dt until all initial particles exceed lifetime.
    ParticleModulePlan no_force = MakePlan(0.0f);
    for (int i = 0; i < 40; ++i)
    {
        CHECK(sim.Step(0.25f, 0u, static_cast<uint32_t>(10 + i), no_force));
        const ParticleSimulationControl &c = sim.GetControl();
        CHECK(c.active_count <= 4u);
        CHECK(c.last_alive_count == c.active_count);
        CHECK(c.dead_count <= 4u);
        CHECK(c.spawn_base == c.active_count);
        CHECK(c.reserved_count == 0u);
    }
    CHECK(sim.GetControl().active_count == 0u);

    // Stable IDs are monotonically new on respawn after full death.
    CHECK(sim.Step(0.1f, 1u, 99u, plan));
    CHECK(sim.GetControl().active_count == 1u);
    const uint32_t new_id = sim.GetStates()[0].stable_id;
    CHECK(new_id == 99u * 4u + 1u);

    // Capacity zero and invalid dt fail closed.
    ParticleSimulationCPU zero;
    CHECK(!zero.Initialize(0u));
    CHECK(!sim.Step(0.0f, 0u, 0u, plan));
    CHECK(!sim.Step(0.3f, 0u, 0u, plan)); // > max 0.25 fixed-step guard

    // Duplicate/unsupported plans must fail rather than silently skip work.
    ParticleModulePlan unsupported;
    unsupported.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    unsupported.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    CHECK(!sim.Step(0.1f, 0u, 0u, unsupported));
}

static void TestInfluencerModules()
{
    constexpr float dt = 0.1f;
    const ParticleState base = MakeDefaultSpawnParticle(0u, 0u, 2u);

    auto run = [&](ParticleModuleKind kind, float p0, float p1, float p2, float p3,
                   float p4, float p5, float p6, float p7) -> ParticleState
    {
        ParticleSimulationCPU sim;
        CHECK(sim.Initialize(2u));
        ParticleModulePlan plan;
        ParticleModuleDesc desc = MakeParticleModuleDesc(kind);
        desc.params[0] = p0; desc.params[1] = p1; desc.params[2] = p2; desc.params[3] = p3;
        desc.params[4] = p4; desc.params[5] = p5; desc.params[6] = p6; desc.params[7] = p7;
        plan.Append(desc);
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
        CHECK(sim.Step(dt, 1u, 0u, plan));
        return sim.GetStates()[0];
    };

    const ParticleState wind = run(ParticleModuleKind::Wind, 2.0f, 0.0f, 0.0f, 0, 0, 0, 0, 0);
    CHECK(Near(wind.velocity[0], base.velocity[0] + 0.2f));
    CHECK(Near(wind.velocity[1], base.velocity[1]));

    const ParticleState drag = run(ParticleModuleKind::Drag, 2.0f, 0, 0, 0, 0, 0, 0, 0);
    CHECK(Near(drag.velocity[0], base.velocity[0] * 0.8f));
    CHECK(Near(drag.velocity[2], base.velocity[2] * 0.8f));

    const ParticleState attract = run(ParticleModuleKind::PointAttractor,
        base.position[0] - 2.0f, base.position[1], base.position[2], 4.0f, 4.0f, 0, 0, 0);
    CHECK(Near(attract.velocity[0], base.velocity[0] - 0.2f));
    const ParticleState repel = run(ParticleModuleKind::PointAttractor,
        base.position[0] - 2.0f, base.position[1], base.position[2], -4.0f, 4.0f, 0, 0, 0);
    CHECK(Near(repel.velocity[0], base.velocity[0] + 0.2f));
    // Outside radius must produce no force.
    const ParticleState out_of_range = run(ParticleModuleKind::PointAttractor,
        base.position[0] + 5.0f, base.position[1], base.position[2], 100.0f, 1.0f, 0, 0, 0);
    CHECK(Near(out_of_range.velocity[0], base.velocity[0]));

    const ParticleState vortex = run(ParticleModuleKind::Vortex,
        base.position[0] - 1.0f, base.position[1], base.position[2],
        2.0f, 2.0f, 0.0f, 0.0f, 1.0f);
    CHECK(Near(vortex.velocity[1], base.velocity[1] + 0.1f));

    const float k = 0.7f, amp = 1.5f;
    const glm::vec3 p(base.position[0] * k, base.position[1] * k, base.position[2] * k);
    const float cx = -std::sin(p.x) * std::sin(p.y) - std::cos(p.z) * std::cos(p.x);
    const float cy = -std::sin(p.y) * std::sin(p.z) - std::cos(p.x) * std::cos(p.y);
    const float cz = -std::sin(p.z) * std::sin(p.x) - std::cos(p.y) * std::cos(p.z);
    const ParticleState curl = run(ParticleModuleKind::CurlNoise, k, amp, 0, 0, 0, 0, 0, 0);
    CHECK(Near(curl.velocity[0], base.velocity[0] + cx * amp * k * dt, 2e-4f));
    CHECK(Near(curl.velocity[1], base.velocity[1] + cy * amp * k * dt, 2e-4f));
    CHECK(Near(curl.velocity[2], base.velocity[2] + cz * amp * k * dt, 2e-4f));

    const ParticleState clamp_max = run(ParticleModuleKind::VelocityClamp, 0.001f, 0, 0, 0, 0, 0, 0, 0);
    const float speed_max = std::sqrt(clamp_max.velocity[0]*clamp_max.velocity[0]
                                    + clamp_max.velocity[1]*clamp_max.velocity[1]
                                    + clamp_max.velocity[2]*clamp_max.velocity[2]);
    CHECK(Near(speed_max, 0.001f, 1e-5f));
    const ParticleState clamp_min = run(ParticleModuleKind::VelocityClamp, 0.0f, 100.0f, 0, 0, 0, 0, 0, 0);
    const float speed_min = std::sqrt(clamp_min.velocity[0]*clamp_min.velocity[0]
                                    + clamp_min.velocity[1]*clamp_min.velocity[1]
                                    + clamp_min.velocity[2]*clamp_min.velocity[2]);
    CHECK(Near(speed_min, 100.0f, 1e-3f));

    // Age curve: size/alpha interpolation and discrete texture-layer sequence.
    uint32_t bad_index = UINT32_MAX;
    CHECK(ValidateComputeParticlePlan(MakeBasicParticleUpdatePlan(), bad_index));
    CHECK(bad_index == UINT32_MAX);

    ParticleSimulationCPU curve_sim;
    CHECK(curve_sim.Initialize(2u));
    ParticleModulePlan curve_plan;
    ParticleModuleDesc curves = MakeParticleModuleDesc(ParticleModuleKind::AgeCurves);
    curves.params[0] = 30.0f; curves.params[1] = 20.0f; // start width/height
    curves.params[2] = 10.0f; curves.params[3] = 8.0f;  // end width/height
    curves.params[4] = 1.0f; curves.params[5] = 0.2f;   // alpha start/end
    curves.params[6] = 2.0f; curves.params[7] = 3.0f;   // first layer / layer count
    curve_plan.Append(curves);
    curve_plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    CHECK(curve_sim.Step(dt, 1u, 0u, curve_plan));
    const ParticleState &curved = curve_sim.GetStates()[0];
    const float t = base.lifetime > 0.0f ? (0.1f / base.lifetime) : 1.0f;
    CHECK(Near(curved.pixel_size[0], 30.0f + (10.0f - 30.0f) * t, 1e-3f));
    CHECK(Near(curved.pixel_size[1], 20.0f + (8.0f - 20.0f) * t, 1e-3f));
    CHECK(Near(curved.color[3], 1.0f + (0.2f - 1.0f) * t, 1e-3f));
    CHECK(curved.texture_layer == 2u);
    CHECK(curved.color[0] == base.color[0] && curved.color[1] == base.color[1]);
    CHECK(curve_sim.GetControl().invalid_count == 0u);
}

static void TestSpawnParamsPushContract()
{
    CHECK(sizeof(ParticleSimulationPush) == 104u);
    CHECK(offsetof(ParticleSimulationPush, spawn_position) == 64u);
    CHECK(offsetof(ParticleSimulationPush, spawn_spread) == 76u);
    CHECK(offsetof(ParticleSimulationPush, spawn_velocity) == 80u);
    CHECK(offsetof(ParticleSimulationPush, spawn_velocity_spread) == 92u);
    CHECK(offsetof(ParticleSimulationPush, spawn_seed) == 96u);

    const ParticleSpawnParams defaults;
    CHECK(ValidateParticleSpawnParams(defaults));
    const ParticleState legacy = MakeDefaultSpawnParticle(3u, 2u, 16u);
    const ParticleState with_defaults = MakeDefaultSpawnParticle(3u, 2u, 16u, defaults);
    for (int k = 0; k < 3; ++k)
    {
        CHECK(legacy.position[k] == with_defaults.position[k]);
        CHECK(legacy.velocity[k] == with_defaults.velocity[k]);
    }
    CHECK(legacy.stable_id == with_defaults.stable_id);
    CHECK(legacy.seed == with_defaults.seed);
    CHECK(legacy.lifetime == with_defaults.lifetime);

    ParticleSpawnParams custom;
    custom.position[0] = 10.0f;
    custom.position[1] = -4.0f;
    custom.position[2] = 6.0f;
    custom.position_spread = 0.0f;
    custom.velocity[0] = 1.0f;
    custom.velocity[1] = 2.0f;
    custom.velocity[2] = 3.0f;
    custom.velocity_spread = 0.0f;
    custom.seed = 7u;
    CHECK(ValidateParticleSpawnParams(custom));
    const ParticleState placed = MakeDefaultSpawnParticle(0u, 0u, 4u, custom);
    CHECK(Near(placed.position[0], 10.0f) && Near(placed.position[1], -4.0f)
          && Near(placed.position[2], 7.0f));
    CHECK(Near(placed.velocity[0], 1.0f) && Near(placed.velocity[1], 2.0f)
          && Near(placed.velocity[2], 3.25f));
    CHECK(placed.stable_id == 1u);
    const ParticleState seeded_other = MakeDefaultSpawnParticle(0u, 0u, 4u);
    CHECK(placed.seed != seeded_other.seed);

    ParticleSpawnParams bad = custom;
    bad.position_spread = -1.0f;
    CHECK(!ValidateParticleSpawnParams(bad));
    bad = custom;
    bad.velocity[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(!ValidateParticleSpawnParams(bad));

    // CPU reference still uses default spawn layout, so default GPU/CPU parity is preserved.
    ParticleSimulationCPU sim;
    CHECK(sim.Initialize(4u));
    ParticleModulePlan plan = MakePlan(0.0f);
    CHECK(sim.Step(0.1f, 1u, 0u, plan));
    const ParticleState expected = MakeDefaultSpawnParticle(0u, 0u, 4u);
    CHECK(Near(sim.GetStates()[0].position[0], expected.position[0] + expected.velocity[0] * 0.1f));
    CHECK(Near(sim.GetStates()[0].position[2], expected.position[2] + expected.velocity[2] * 0.1f));
}

int main()
{
    logger::InitLogger(OS_TEXT("TestParticleSimulation"));
    TestSpawnAndLinearIntegration();
    TestGravityAndRotationIntegration();
    TestCapacityOverflowAndDeathRecycle();
    TestInfluencerModules();
    TestSpawnParamsPushContract();
    if (g_fail > 0)
    {
        GLogError(u8"=== TestParticleSimulation: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestParticleSimulation: 全部测试通过 ===");
    return 0;
}
