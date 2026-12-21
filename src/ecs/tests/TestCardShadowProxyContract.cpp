#include<hgl/scene/render/CardShadowProxyContract.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/ecs/core/RenderPassScopeState.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<cmath>

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::scene::render;

static int g_fail = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);      \
            ++g_fail;                                                             \
        }                                                                         \
    } while (0)

static void TestDefaultAndSelection()
{
    CardShadowProxyConfig config;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::Ok);
    auto resolved = ResolveCardShadowProjection(true, config);
    CHECK(resolved.validation == CardShadowProxyValidation::Ok
       && resolved.projection == CardShadowProjection::Body);

    resolved = ResolveCardShadowProjection(false, config);
    CHECK(resolved.projection == CardShadowProjection::Disabled);

    config.selection = CardShadowSelection::Disabled;
    CHECK(ResolveCardShadowProjection(true, config).projection == CardShadowProjection::Disabled);

    config.selection = CardShadowSelection::Body;
    CHECK(ResolveCardShadowProjection(true, config).projection == CardShadowProjection::Body);
    CHECK(ResolveCardShadowProjection(false, config).projection == CardShadowProjection::Disabled);

    config.selection = static_cast<CardShadowSelection>(99u);
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::InvalidSelection);
    CHECK(ResolveCardShadowProjection(true, config).projection == CardShadowProjection::Disabled);
}

static void TestCardRequiresCompleteResources()
{
    CardShadowProxyConfig config;
    config.selection = CardShadowSelection::SunFacingCard;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::InvalidSize);

    config.width = 3.0f;
    config.height = 5.0f;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::MissingTexture);
    CHECK(ResolveCardShadowProjection(false, config).validation == CardShadowProxyValidation::MissingTexture);

    config.anchor_local[1] = NAN;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::InvalidAnchor);
    config.anchor_local[1] = 0.0f;

    config.texture = TextureHandle::FromRaw((uint64_t(1) << 32u) | (uint64_t(1) << 8u) | 2u, 1u);
    CHECK(config.texture.IsValid() && config.texture.IsKindOfTag());
    config.alpha_cutoff = 0.0f;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::InvalidAlphaCutoff);
    config.alpha_cutoff = 1.0f;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::InvalidAlphaCutoff);

    config.alpha_cutoff = 0.5f;
    const auto resolved = ResolveCardShadowProjection(true, config);
    CHECK(resolved.validation == CardShadowProxyValidation::Ok
       && resolved.projection == CardShadowProjection::SunFacingCard);
    CHECK(ResolveCardShadowProjection(false, config).projection == CardShadowProjection::Disabled);

    config.exclude_self = true;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::Ok);
    CHECK(ResolveCardShadowProjection(true, config).validation == CardShadowProxyValidation::Ok);
    CHECK(ResolveCardShadowProjection(true, config).projection == CardShadowProjection::SunFacingCard);
    CHECK(ResolveCardShadowProjection(false, config).projection == CardShadowProjection::Disabled);

    config.selection = CardShadowSelection::Body;
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::Ok);
    CHECK(ResolveCardShadowProjection(true, config).projection == CardShadowProjection::Body);
    config.selection = CardShadowSelection::Disabled;
    CHECK(ResolveCardShadowProjection(true, config).projection == CardShadowProjection::Disabled);
}

static void TestOwnerIdentityNeverAliasesOrReuses()
{
    const ShadowOwnerId first = CardShadowOwnerIdAllocator::Allocate();
    const ShadowOwnerId second = CardShadowOwnerIdAllocator::Allocate();
    CHECK(first != kInvalidShadowOwnerId && second != kInvalidShadowOwnerId && first != second);

    // Overflow must saturate to invalid rather than wrapping and reusing IDs.
    hgl::atom<uint64_t> near_limit{ CardShadowOwnerIdAllocator::kMaxSingleOwnerId };
    CHECK(CardShadowOwnerIdAllocator::AllocateFrom(near_limit) == CardShadowOwnerIdAllocator::kMaxSingleOwnerId);
    CHECK(CardShadowOwnerIdAllocator::AllocateFrom(near_limit) == kInvalidShadowOwnerId);
    CHECK(CardShadowOwnerIdAllocator::AllocateFrom(near_limit) == kInvalidShadowOwnerId);

    const ShadowOwnerId entity = MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 3u), 1u);
    const ShadowOwnerId other_world = MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 3u), 2u);
    CHECK(entity != kInvalidShadowOwnerId && entity != first && entity != second && entity != other_world);
    CHECK(entity == MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 3u), 1u));
    CHECK(entity != MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 4u), 1u));
    CHECK(MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 0u), 1u) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdFromEntity(hgl::render::EntityID::Invalid(), 1u) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 0x800000u), 1u) == kInvalidShadowOwnerId);
    // Domain 0 is the exhausted-world sentinel and must reject in the encoder
    // itself, not only in the GPU helper predicate below.
    CHECK(MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 3u), 0u) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdFromEntity(hgl::render::EntityID(42u, 0x7FFFFFu), 255u) != kInvalidShadowOwnerId);
    // Mirrors the GPU cull predicate: 23-bit generation and non-zero domain.
    CHECK(!IsValidShadowOwnerEntityGeneration(0u, 1u));
    CHECK(!IsValidShadowOwnerEntityGeneration(0x800000u, 1u));
    CHECK(IsValidShadowOwnerEntityGeneration(0x7FFFFFu, 1u));
    CHECK(!IsValidShadowOwnerEntityGeneration(1u, 0u));
    // World domain occupies bits 55..62; generation bits 32..54.
    const ShadowOwnerId domain7 = MakeShadowOwnerIdFromEntity(hgl::render::EntityID(9u, 5u), 7u);
    CHECK(((domain7 >> 55u) & 0xFFu) == 7u);
    CHECK(((domain7 >> 32u) & 0x7FFFFFu) == 5u);
    CHECK((domain7 & 0xFFFFFFFFu) == 9u);

    const ShadowOwnerId instance0 = CardShadowInstanceOwnerAllocator::Allocate();
    const ShadowOwnerId instance1 = CardShadowInstanceOwnerAllocator::Allocate();
    CHECK(instance0 != kInvalidShadowOwnerId && instance1 != kInvalidShadowOwnerId && instance0 != instance1);
    CHECK((instance0 & CardShadowInstanceOwnerAllocator::kInstanceStateBit) != 0u);
    CHECK((instance0 & (uint64_t(1) << 63u)) == 0u);
    CHECK(instance0 != first && instance0 != second && instance0 != entity);

    // Per-instance sequence overflow saturates instead of wrapping/reusing IDs.
    hgl::atom<uint64_t> near_instance_limit{ CardShadowInstanceOwnerAllocator::kMaxInstanceSequence };
    const ShadowOwnerId last_instance = CardShadowInstanceOwnerAllocator::AllocateFrom(near_instance_limit);
    CHECK(last_instance != kInvalidShadowOwnerId && last_instance != instance0 && last_instance != instance1);
    CHECK((last_instance & CardShadowInstanceOwnerAllocator::kInstanceStateBit) != 0u);
    CHECK(CardShadowInstanceOwnerAllocator::AllocateFrom(near_instance_limit) == kInvalidShadowOwnerId);
    CHECK(CardShadowInstanceOwnerAllocator::AllocateFrom(near_instance_limit) == kInvalidShadowOwnerId);
}

static void TestExplicitRenderPassRoutes()
{
    hgl::ecs::RenderPassScopeState scope;
    CHECK(scope.GetRoute() == hgl::ecs::RenderPassRoute::Color);
    CHECK(!scope.IsShadowPass() && !scope.IsShadowMapPass() && !scope.IsOrdinaryShadowPass());

    scope.BeginRoute(hgl::ecs::RenderPassRoute::ShadowMap);
    CHECK(scope.IsShadowPass() && scope.IsShadowMapPass() && scope.IsOrdinaryShadowPass());
    CHECK(!scope.IsCardShadowLayerPass() && scope.GetCardShadowLayer() == 0u);
    CHECK(!scope.HasReferenceCameraSlot());
    scope.SetShadowOrigin(glm::vec3(1.0f));
    scope.SetReferenceCameraSlot(3u);
    CHECK(scope.HasReferenceCameraSlot() && scope.GetReferenceCameraSlot() == 3u);
    scope.BeginRoute(hgl::ecs::RenderPassRoute::CardShadowLayer1);
    CHECK(scope.IsShadowPass() && scope.IsShadowMapPass() && !scope.IsOrdinaryShadowPass());
    CHECK(scope.IsCardShadowLayerPass() && scope.IsCardShadowLayer1Pass());
    CHECK(!scope.IsCardShadowLayer2Pass() && scope.GetCardShadowLayer() == 1u);
    CHECK(!scope.HasShadowOrigin());
    CHECK(!scope.HasReferenceCameraSlot());
    scope.BeginRoute(hgl::ecs::RenderPassRoute::CardShadowLayer2);
    CHECK(scope.IsCardShadowLayerPass() && scope.IsCardShadowLayer2Pass());
    CHECK(scope.GetCardShadowLayer() == 2u);

    scope.BeginRoute(hgl::ecs::RenderPassRoute::GenericShadow);
    CHECK(scope.IsShadowPass() && !scope.IsShadowMapPass() && !scope.IsOrdinaryShadowPass());
    CHECK(!scope.IsCardShadowLayerPass());

    scope.BeginShadow(true, false);
    CHECK(scope.GetRoute() == hgl::ecs::RenderPassRoute::GenericShadow && scope.IsShadowPass());
    scope.BeginShadow(true, true);
    CHECK(scope.GetRoute() == hgl::ecs::RenderPassRoute::ShadowMap && scope.IsOrdinaryShadowPass());
    scope.SetReferenceCameraSlot(0u);
    CHECK(scope.HasReferenceCameraSlot() && scope.GetReferenceCameraSlot() == 0u);
    scope.ClearShadow();
    CHECK(scope.GetRoute() == hgl::ecs::RenderPassRoute::Color);
    CHECK(!scope.IsShadowPass() && !scope.IsShadowMapPass() && !scope.IsCardShadowLayerPass());
    CHECK(!scope.HasReferenceCameraSlot());
}

static void TestInstanceBatchOwnerSurvivesClearAndConfigure()
{
    ssbo::InstanceTransformBatchConfig cfg;
    InstanceBatch batch;
    const ShadowOwnerId owner = batch.GetShadowOwnerId();
    CHECK(owner != kInvalidShadowOwnerId);
    CHECK(batch.Configure(cfg, 4u));
    ssbo::InstanceTransformRow row;
    CHECK(batch.AddInstance(row) == 0u);
    batch.Clear();
    CHECK(batch.GetShadowOwnerId() == owner);
    CHECK(batch.Configure(cfg, 8u));
    CHECK(batch.GetShadowOwnerId() == owner);

    ssbo::InstanceTransformRow row_a;
    ssbo::InstanceTransformRow row_b;
    CHECK(batch.AddInstance(row_a) == 0u);
    CHECK(batch.AddInstance(row_b) == 1u);
    const ShadowOwnerId row0_owner = batch.GetInstanceShadowOwner(0u);
    const ShadowOwnerId row1_owner = batch.GetInstanceShadowOwner(1u);
    CHECK(row0_owner != kInvalidShadowOwnerId && row1_owner != kInvalidShadowOwnerId);
    CHECK(row0_owner != row1_owner);
    CHECK(batch.GetInstanceShadowOwner(2u) == kInvalidShadowOwnerId);

    // In-place logical updates keep each instance's identity.
    CHECK(batch.SetInstance(0u, row_b));
    CHECK(batch.GetInstanceShadowOwner(0u) == row0_owner);
    CHECK(batch.GetInstanceShadowOwner(1u) == row1_owner);
    CHECK(batch.GetInstanceShadowOwner(2u) == kInvalidShadowOwnerId);

    // Clear retires ids; a new instance reusing row 0 must not alias old rows.
    batch.Clear();
    CHECK(batch.GetShadowOwnerId() == owner);
    CHECK(batch.GetInstanceShadowOwner(0u) == kInvalidShadowOwnerId);
    CHECK(batch.GetInstanceShadowOwner(1u) == kInvalidShadowOwnerId);
    CHECK(batch.AddInstance(row_a) == 0u);
    const ShadowOwnerId cleared_row0_owner = batch.GetInstanceShadowOwner(0u);
    CHECK(cleared_row0_owner != kInvalidShadowOwnerId);
    CHECK(cleared_row0_owner != row0_owner && cleared_row0_owner != row1_owner);

    // Reconfigure also retires ids rather than resetting a per-row generation.
    CHECK(batch.Configure(cfg, 8u));
    CHECK(batch.GetShadowOwnerId() == owner);
    CHECK(batch.GetInstanceShadowOwner(0u) == kInvalidShadowOwnerId);
    CHECK(batch.AddInstance(row_a) == 0u);
    const ShadowOwnerId reconfigured_row0_owner = batch.GetInstanceShadowOwner(0u);
    CHECK(reconfigured_row0_owner != kInvalidShadowOwnerId);
    CHECK(reconfigured_row0_owner != row0_owner
       && reconfigured_row0_owner != row1_owner
       && reconfigured_row0_owner != cleared_row0_owner);

    InstanceBatch other;
    CHECK(other.GetShadowOwnerId() != owner);
    CHECK(other.Configure(cfg, 2u));
    CHECK(other.AddInstance(row_a) == 0u);
    const ShadowOwnerId other_row0_owner = other.GetInstanceShadowOwner(0u);
    CHECK(other_row0_owner != kInvalidShadowOwnerId);
    CHECK(other_row0_owner != row0_owner
       && other_row0_owner != row1_owner
       && other_row0_owner != cleared_row0_owner
       && other_row0_owner != reconfigured_row0_owner);
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowProxyContract"));
    TestDefaultAndSelection();
    TestCardRequiresCompleteResources();
    TestExplicitRenderPassRoutes();
    TestOwnerIdentityNeverAliasesOrReuses();
    TestInstanceBatchOwnerSurvivesClearAndConfigure();

    if (g_fail)
    {
        GLogError(u8"=== TestCardShadowProxyContract: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestCardShadowProxyContract: 全部测试通过 ===");
    return 0;
}
