#include<hgl/scene/particle/ParticleSimulation.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<cmath>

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

    // Unsupported influencer kinds must fail rather than silently skip.
    ParticleModulePlan unsupported;
    unsupported.Append(MakeParticleModuleDesc(ParticleModuleKind::Wind));
    CHECK(!sim.Step(0.1f, 0u, 0u, unsupported));
}

int main()
{
    logger::InitLogger(OS_TEXT("TestParticleSimulation"));
    TestSpawnAndLinearIntegration();
    TestGravityAndRotationIntegration();
    TestCapacityOverflowAndDeathRecycle();
    if (g_fail > 0)
    {
        GLogError(u8"=== TestParticleSimulation: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestParticleSimulation: 全部测试通过 ===");
    return 0;
}
