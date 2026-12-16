#include<hgl/scene/render/CardShadowProxyContract.h>
#include<hgl/scene/render/InstanceBatch.h>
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
    CHECK(ValidateCardShadowProxyConfig(config) == CardShadowProxyValidation::UnsupportedSelfExclusion);
    CHECK(ResolveCardShadowProjection(true, config).validation == CardShadowProxyValidation::UnsupportedSelfExclusion);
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

    const ShadowOwnerId entity = MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 3u), 1u);
    const ShadowOwnerId other_world = MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 3u), 2u);
    CHECK(entity != kInvalidShadowOwnerId && entity != first && entity != second && entity != other_world);
    CHECK(entity == MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 3u), 1u));
    CHECK(entity != MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 4u), 1u));
    CHECK(MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 0u)) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID::Invalid()) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 0x800000u)) == kInvalidShadowOwnerId);

    const ShadowOwnerId row0 = MakeShadowOwnerIdForBatchInstance(5u, 0u);
    const ShadowOwnerId row1 = MakeShadowOwnerIdForBatchInstance(5u, 1u);
    const ShadowOwnerId other_batch_row0 = MakeShadowOwnerIdForBatchInstance(6u, 0u);
    CHECK(row0 != kInvalidShadowOwnerId && row0 != row1 && row0 != other_batch_row0);
    CHECK(row0 != first && row0 != entity);
    CHECK(MakeShadowOwnerIdForBatchInstance(0u, 0u) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdForBatchInstance(0x40000000u, 0u) == kInvalidShadowOwnerId);

    hgl::atom<uint64_t> near_scope_limit{ CardShadowBatchScopeAllocator::kMaxBatchScopeId };
    CHECK(CardShadowBatchScopeAllocator::AllocateFrom(near_scope_limit) == CardShadowBatchScopeAllocator::kMaxBatchScopeId);
    CHECK(CardShadowBatchScopeAllocator::AllocateFrom(near_scope_limit) == 0u);
    CHECK(CardShadowBatchScopeAllocator::AllocateFrom(near_scope_limit) == 0u);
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
    CHECK(batch.GetInstanceShadowOwner(0u) == row0_owner);
    batch.Clear();
    CHECK(batch.GetShadowOwnerId() == owner);
    CHECK(batch.GetInstanceShadowOwner(0u) == kInvalidShadowOwnerId);
    CHECK(batch.Configure(cfg, 8u));
    CHECK(batch.GetShadowOwnerId() == owner);

    InstanceBatch other;
    CHECK(other.GetShadowOwnerId() != owner);
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowProxyContract"));
    TestDefaultAndSelection();
    TestCardRequiresCompleteResources();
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
