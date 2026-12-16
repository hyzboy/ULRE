#include<hgl/scene/particle/ParticleAttributeContract.h>
#include<hgl/scene/particle/ParticleStageContract.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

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

int main()
{
    logger::InitLogger(OS_TEXT("TestParticleContract"));
    TestParticleStateABI();
    TestAttributeLayout();
    TestStagePlanValidation();
    if (g_fail > 0)
    {
        GLogError(u8"=== TestParticleContract: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestParticleContract: 全部测试通过 ===");
    return 0;
}
