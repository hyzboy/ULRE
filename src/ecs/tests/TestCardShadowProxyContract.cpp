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
}

static void TestOwnerIdentityNeverAliasesOrReuses()
{
    const ShadowOwnerId first = CardShadowOwnerIdAllocator::Allocate();
    const ShadowOwnerId second = CardShadowOwnerIdAllocator::Allocate();
    CHECK(first != kInvalidShadowOwnerId && second != kInvalidShadowOwnerId && first != second);

    const ShadowOwnerId entity = MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 3u));
    CHECK(entity != kInvalidShadowOwnerId && entity != first && entity != second);
    CHECK(entity == MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 3u)));
    CHECK(entity != MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 4u)));
    CHECK(MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 0u)) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID::Invalid()) == kInvalidShadowOwnerId);
    CHECK(MakeShadowOwnerIdFromEntity(hgl::ecs::EntityID(42u, 0x80000000u)) == kInvalidShadowOwnerId);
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
