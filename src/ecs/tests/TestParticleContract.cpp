#include<hgl/scene/particle/ParticleAttributeContract.h>
#include<hgl/scene/particle/ParticleStageContract.h>
#include<hgl/ecs/components/ParticleEmitterComponent.h>
#include<hgl/ecs/support/particle/ParticleEmitterScheduler.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<cmath>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene::particle;

static int g_fail = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);      \
            ++g_fail;                                                             \
        }                                                                         \
    } while (0)

static void TestParticleStateABI()
{
    CHECK(sizeof(ParticleState) == 128u);
    CHECK(alignof(ParticleState) == 16u);

    const ParticleState state;
    CHECK(state.position[0] == 0.0f && state.velocity[2] == 0.0f);
    CHECK(state.rotation[3] == 1.0f);
    CHECK(state.pixel_size[0] == 32.0f && state.pixel_size[1] == 32.0f);
    CHECK(state.color[3] == 1.0f);
    CHECK(state.lifetime == 1.0f);
    CHECK(state.stable_id == 0u && state.texture_layer == 0u);
    CHECK(state._reserved[0] == 0u && state._reserved[5] == 0u);

    ParticleState s;
    s.stable_id = 42u;
    s.position[0] = 7.0f;
    s.texture_layer = 3u;
    ParticleState copy = s;
    CHECK(copy.stable_id == 42u && copy.position[0] == 7.0f && copy.texture_layer == 3u);
}

static void TestAttributeLayout()
{
    const ParticleAttributeLayout layout = BuildParticleStateLayout();
    CHECK(layout.stride == 128u);
    CHECK(layout.slice_count == static_cast<uint32_t>(ParticleAttribute::Count));
    CHECK(layout.enabled_mask == kParticleAttributeAllMask);

    const auto *pos = layout.Find(ParticleAttribute::Position);
    CHECK(pos && pos->offset == 0u && pos->components == 3u
          && pos->type == ParticleAttributeType::Float32);
    const auto *rot = layout.Find(ParticleAttribute::Rotation);
    CHECK(rot && rot->offset == 32u && rot->components == 4u);
    const auto *id = layout.Find(ParticleAttribute::StableID);
    CHECK(id && id->offset == 100u && id->components == 1u
          && id->type == ParticleAttributeType::Uint32);
    const auto *layer = layout.Find(ParticleAttribute::TextureLayer);
    CHECK(layer && layer->offset == 72u && layer->type == ParticleAttributeType::Uint32);
    const auto *color = layout.Find(ParticleAttribute::Color);
    CHECK(color && color->offset == 80u && color->components == 4u);

    CHECK(layout.Has(ParticleAttribute::Age));
    CHECK((ParticleAttributeBit(ParticleAttribute::Velocity)
         & ParticleAttributeBit(ParticleAttribute::Position)) == 0u);
}

static void TestStagePlanValidation()
{
    const ParticleModulePlan plan = MakeBasicParticleUpdatePlan();
    CHECK(plan.GetCount() == 10u);
    CHECK(ValidateParticleModulePlan(plan).valid);

    // Module order is deterministic and stage-grouped.
    uint32_t last_stage = 0u;
    for (uint32_t i = 0u; i < plan.GetCount(); ++i)
    {
        const ParticleModuleDesc *m = plan.Get(i);
        CHECK(m != nullptr);
        if (!m) continue;
        const uint32_t stage = static_cast<uint32_t>(m->stage);
        if (i > 0u) CHECK(stage >= last_stage);
        last_stage = stage;
    }

    // A manually reversed stage order must be rejected.
    ParticleModulePlan bad;
    ParticleModuleDesc gravity = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
    ParticleModuleDesc spawn = MakeParticleModuleDesc(ParticleModuleKind::SpawnDefaults);
    CHECK(gravity.stage == ParticleModuleStage::ParticleUpdate);
    CHECK(spawn.stage == ParticleModuleStage::ParticleSpawn);
    bad.Append(gravity);
    bad.Append(spawn);
    const ParticleModuleValidation reversed = ValidateParticleModulePlan(bad);
    CHECK(!reversed.valid);
    CHECK(reversed.offending_index == 1u);

    // Multiple motion integrators are rejected.
    ParticleModulePlan twice;
    twice.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    twice.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    const ParticleModuleValidation multi = ValidateParticleModulePlan(twice);
    CHECK(!multi.valid);

    // Tampering with required access masks is rejected.
    ParticleModulePlan tampered;
    ParticleModuleDesc bad_access = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
    bad_access.writes = 0u;
    tampered.Append(bad_access);
    CHECK(!ValidateParticleModulePlan(tampered).valid);

    // Internal stages cannot be injected by user modules.
    ParticleModulePlan internal;
    ParticleModuleDesc compact = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
    compact.stage = ParticleModuleStage::ParticleCompact;
    internal.Append(compact);
    CHECK(!ValidateParticleModulePlan(internal).valid);

    // Empty plan is valid: caller may run without any update modules.
    ParticleModulePlan empty;
    CHECK(ValidateParticleModulePlan(empty).valid);
}

static ParticleModulePlan MakeUpdatePlan()
{
    ParticleModulePlan plan;
    ParticleModuleDesc gravity = MakeParticleModuleDesc(ParticleModuleKind::Gravity);
    gravity.params[2] = -1.0f;
    plan.Append(gravity);
    plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    return plan;
}

static ComponentRow::Identity MakeEmitterIdentity(const uint32_t index, const uint32_t generation = 1u)
{
    return ComponentRow::Identity{ EntityID(index, 1u), ComponentType::ParticleEmitter, generation };
}

static void TestParticleEmitterComponentRow()
{
    ParticleEmitterComponent component;
    CHECK(component.capacity == 64u && component.seed == 0u && component.burst == 0u);
    CHECK(component.fixed_dt > 0.0f && component.fixed_dt <= 0.25f);
    CHECK(component.max_substeps >= 1u && component.max_substeps <= kParticleEmitterMaxSubsteps);
    CHECK(component.enabled && !component.paused);
    CHECK(component.requested_revision == 1u && component.published_revision == 0u);
    CHECK(component.status == ParticleEmitterStatus::Pending);
    CHECK(ValidateParticleEmitterConfig(component, nullptr));

    const uint32_t revision = component.requested_revision;
    component.SetCapacity(128u);
    component.SetSeed(7u);
    component.SetBurst(3u);
    component.SetRate(12.5f);
    component.SetFixedDt(0.05f);
    component.SetMaxSubsteps(2u);
    component.SetSpawnPosition(1.0f, 2.0f, 3.0f);
    component.SetSpawnVelocity(0.0f, 0.0f, 4.0f);
    component.SetModulePlan(MakeUpdatePlan());
    CHECK(component.requested_revision == revision + 9u);
    CHECK(component.capacity == 128u && component.seed == 7u && component.burst == 3u);
    CHECK(component.spawn_position[2] == 3.0f && component.spawn_velocity[2] == 4.0f);
    CHECK(component.module_plan.GetCount() == 2u);
    CHECK(ValidateParticleEmitterConfig(component, nullptr));

    component.SetPaused(true);
    CHECK(component.paused && component.status == ParticleEmitterStatus::Pending);
    component.SetEnabled(false);
    CHECK(!component.enabled && component.status == ParticleEmitterStatus::Pending);

    ParticleEmitterComponent bad = component;
    bad.SetCapacity(0u);
    const char *reason = nullptr;
    CHECK(!ValidateParticleEmitterConfig(bad, &reason) && reason != nullptr);
    bad = component;
    bad.SetFixedDt(0.5f);
    CHECK(!ValidateParticleEmitterConfig(bad, nullptr));
    bad = component;
    bad.SetMaxSubsteps(kParticleEmitterMaxSubsteps + 1u);
    CHECK(!ValidateParticleEmitterConfig(bad, nullptr));
    bad = component;
    bad.SetRate(-1.0f);
    CHECK(!ValidateParticleEmitterConfig(bad, nullptr));
    bad = component;
    ParticleModulePlan invalid_plan;
    invalid_plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    invalid_plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
    bad.SetModulePlan(invalid_plan);
    CHECK(!ValidateParticleEmitterConfig(bad, nullptr));
}

static void TestEmitterSchedulerIndependentRecords()
{
    ParticleEmitterComponent emitter_a;
    emitter_a.SetCapacity(16u);
    emitter_a.SetBurst(1u);
    emitter_a.SetRate(10.0f);
    emitter_a.SetFixedDt(0.1f);
    emitter_a.SetMaxSubsteps(2u);
    emitter_a.SetModulePlan(MakeUpdatePlan());

    ParticleEmitterComponent emitter_b;
    emitter_b.SetCapacity(8u);
    emitter_b.SetRate(5.0f);
    emitter_b.SetFixedDt(0.2f);
    emitter_b.SetMaxSubsteps(1u);
    emitter_b.SetModulePlan(MakeUpdatePlan());

    const ComponentRow::Identity identity_a = MakeEmitterIdentity(1u);
    const ComponentRow::Identity identity_b = MakeEmitterIdentity(2u);

    ParticleEmitterScheduler scheduler;
    scheduler.Ensure(identity_a, emitter_a);
    scheduler.Ensure(identity_b, emitter_b);
    CHECK(scheduler.GetCount() == 2);

    ParticleEmitterTickOutput out_a;
    ParticleEmitterTickOutput out_b;
    ParticleEmitterStatus status_a = ParticleEmitterStatus::Pending;
    ParticleEmitterStatus status_b = ParticleEmitterStatus::Pending;

    CHECK(scheduler.AdvanceTick(identity_a, emitter_a, 0.25, true, out_a, status_a));
    CHECK(status_a == ParticleEmitterStatus::Running);
    CHECK(out_a.substep_count == 2u);
    CHECK(out_a.substeps[0].spawn_step_id == 0u && out_a.substeps[1].spawn_step_id == 1u);
    CHECK(out_a.substeps[0].spawn_count == 2u); // burst=1 + rate*dt=1
    CHECK(out_a.substeps[1].spawn_count == 1u);
    CHECK(out_a.total_spawn == 3u);
    CHECK(std::fabs(out_a.remaining_time - 0.05) < 1e-6);

    CHECK(scheduler.AdvanceTick(identity_b, emitter_b, 0.25, true, out_b, status_b));
    CHECK(status_b == ParticleEmitterStatus::Running);
    CHECK(out_b.substep_count == 1u);
    CHECK(out_b.substeps[0].spawn_count == 1u);
    CHECK(out_b.substeps[0].spawn_step_id == 0u);
    CHECK(std::fabs(out_b.remaining_time - 0.05) < 1e-6);

    ParticleEmitterScheduleRecord *record_a = scheduler.Find(identity_a);
    ParticleEmitterScheduleRecord *record_b = scheduler.Find(identity_b);
    CHECK(record_a && record_b && record_a != record_b);
    CHECK(record_a && record_a->next_step_id == 2u && record_a->total_steps == 2u);
    CHECK(record_b && record_b->next_step_id == 1u && record_b->total_steps == 1u);

    // Pause retains accumulated time and step identity; the other emitter keeps advancing.
    emitter_b.SetPaused(true);
    CHECK(scheduler.AdvanceTick(identity_b, emitter_b, 0.25, true, out_b, status_b));
    CHECK(status_b == ParticleEmitterStatus::Paused && out_b.substep_count == 0u);
    record_b = scheduler.Find(identity_b);
    CHECK(record_b && std::fabs(record_b->accumulated_time - 0.05) < 1e-6
          && record_b->next_step_id == 1u && record_b->burst_remaining == 0u);
    CHECK(scheduler.AdvanceTick(identity_a, emitter_a, 0.05, true, out_a, status_a));
    CHECK(status_a == ParticleEmitterStatus::Running && out_a.substep_count == 1u);
    CHECK(out_a.substeps[0].spawn_count == 1u && out_a.substeps[0].spawn_step_id == 2u);

    emitter_b.SetPaused(false);
    CHECK(scheduler.AdvanceTick(identity_b, emitter_b, 0.15, true, out_b, status_b));
    CHECK(out_b.substep_count == 1u && out_b.substeps[0].spawn_step_id == 1u
          && out_b.substeps[0].spawn_count == 1u); // carried 0.05 + 0.15 -> 0.2, rate*0.2 = 1
    // No-submit tick accumulates time without consuming fixed steps.
    record_b = scheduler.Find(identity_b);
    const uint32_t step_before = record_b ? record_b->next_step_id : 0u;
    const double time_before = record_b ? record_b->accumulated_time : 0.0;
    CHECK(scheduler.AdvanceTick(identity_b, emitter_b, 0.2, false, out_b, status_b));
    CHECK(out_b.substep_count == 0u && status_b == ParticleEmitterStatus::Running);
    record_b = scheduler.Find(identity_b);
    CHECK(record_b && record_b->next_step_id == step_before
          && std::fabs(record_b->accumulated_time - (time_before + 0.2)) < 1e-6);

    // Disabled/invalid configs do not advance.
    emitter_b.SetEnabled(false);
    CHECK(!scheduler.AdvanceTick(identity_b, emitter_b, 0.2, true, out_b, status_b));
    CHECK(status_b == ParticleEmitterStatus::Disabled);
    emitter_a.SetFixedDt(0.0f);
    CHECK(!scheduler.AdvanceTick(identity_a, emitter_a, 0.1, true, out_a, status_a));
    CHECK(status_a == ParticleEmitterStatus::InvalidConfig);

    // Identity replacement retires the old record and starts a fresh step sequence.
    CHECK(scheduler.Remove(identity_a));
    CHECK(scheduler.Find(identity_a) == nullptr);
    ParticleEmitterComponent emitter_a_new = emitter_a;
    emitter_a_new.SetFixedDt(0.1f);
    CHECK(scheduler.Ensure(identity_a, emitter_a_new) != nullptr);
    CHECK(scheduler.AdvanceTick(identity_a, emitter_a_new, 0.1, true, out_a, status_a));
    CHECK(out_a.substep_count == 1u && out_a.substeps[0].spawn_step_id == 0u);
}

int main()
{
    logger::InitLogger(OS_TEXT("TestParticleContract"));
    TestParticleStateABI();
    TestAttributeLayout();
    TestStagePlanValidation();
    TestParticleEmitterComponentRow();
    TestEmitterSchedulerIndependentRecords();
    if (g_fail > 0)
    {
        GLogError(u8"=== TestParticleContract: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestParticleContract: 全部测试通过 ===");
    return 0;
}
