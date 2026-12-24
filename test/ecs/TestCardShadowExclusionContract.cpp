#include<hgl/scene/render/CardShadowExclusionContract.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>
#include<cmath>

using namespace hgl;
using namespace hgl::scene::render;

static int g_fail = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);      \
            ++g_fail;                                                             \
        }                                                                         \
    } while (0)

static void TestEmptyAndReversedDepthResolution()
{
    ShadowDepthLayers layers;
    const auto empty = ResolveExcludedShadowDepth(layers, 11u);
    CHECK(empty.validity == ShadowDepthValidity::Empty && empty.depth == 0.0f);

    // Reversed-Z: 0.8 is nearer than 0.4.
    CHECK(InsertShadowLayerCandidate(layers, { 0.4f, 11u }));
    CHECK(InsertShadowLayerCandidate(layers, { 0.8f, 22u }));
    CHECK(InsertShadowLayerCandidate(layers, { 0.6f, 11u }));
    CHECK(layers.nearest_owner == 22u && layers.nearest_depth == 0.8f);
    CHECK(layers.secondary_owner == 11u && layers.secondary_depth == 0.6f);

    const auto own = ResolveExcludedShadowDepth(layers, 22u);
    CHECK(own.validity == ShadowDepthValidity::Valid && own.depth == 0.6f);
    const auto second_owner = ResolveExcludedShadowDepth(layers, 11u);
    CHECK(second_owner.validity == ShadowDepthValidity::Valid && second_owner.depth == 0.8f);
    const auto background = ResolveExcludedShadowDepth(layers, 33u);
    CHECK(background.validity == ShadowDepthValidity::Valid && background.depth == 0.8f);
    const auto unassigned = ResolveExcludedShadowDepth(layers, kInvalidShadowOwnerId);
    CHECK(unassigned.validity == ShadowDepthValidity::Valid && unassigned.depth == 0.8f);

    ShadowDepthLayers own_only;
    CHECK(InsertShadowLayerCandidate(own_only, { 0.7f, 22u }));
    CHECK(ResolveExcludedShadowDepth(own_only, 22u).validity == ShadowDepthValidity::Empty);
    CHECK(ResolveExcludedShadowDepth(own_only, 33u).validity == ShadowDepthValidity::Valid);
    CHECK(ResolveExcludedShadowDepth(own_only, 33u).depth == 0.7f);
}

static void TestInsertionOrderDoesNotChangeLayerMeaning()
{
    const ShadowDepthCandidate candidates[] = {
        { 0.45f, 50u }, { 0.85f, 10u }, { 0.70f, 30u }, { 0.90f, 10u },
        { 0.80f, 20u }, { 0.55f, 40u }, { 0.95f, 10u }, { 0.30f, 60u }
    };
    ShadowDepthLayers expected_reference;
    for (const auto &candidate : candidates)
        InsertShadowLayerCandidate(expected_reference, candidate);

    for (uint32_t offset = 0u; offset < 8u; ++offset)
    {
        ShadowDepthLayers layers;
        for (uint32_t i = 0u; i < 8u; ++i)
            InsertShadowLayerCandidate(layers, candidates[(i + offset) % 8u]);
        CHECK(layers.nearest_owner == expected_reference.nearest_owner);
        CHECK(layers.nearest_depth == expected_reference.nearest_depth);
        CHECK(layers.secondary_owner == expected_reference.secondary_owner);
        CHECK(layers.secondary_depth == expected_reference.secondary_depth);
        CHECK(layers.nearest_owner == 10u && layers.nearest_depth == 0.95f);
        CHECK(layers.secondary_owner == 20u && layers.secondary_depth == 0.80f);
        CHECK(ResolveExcludedShadowDepth(layers, 10u).depth == 0.80f);
        CHECK(ResolveExcludedShadowDepth(layers, 20u).depth == 0.95f);
    }
}

static void TestSameOwnerFragmentsAndEqualDepths()
{
    ShadowDepthLayers layers;
    InsertShadowLayerCandidate(layers, { 0.90f, 10u });
    InsertShadowLayerCandidate(layers, { 0.80f, 10u });
    InsertShadowLayerCandidate(layers, { 0.50f, 20u });
    CHECK(layers.nearest_owner == 10u && layers.secondary_owner == 20u);
    CHECK(ResolveExcludedShadowDepth(layers, 10u).depth == 0.50f);
    CHECK(ResolveExcludedShadowDepth(layers, 20u).depth == 0.90f);

    ShadowDepthLayers equal_depth;
    InsertShadowLayerCandidate(equal_depth, { 0.75f, 10u });
    InsertShadowLayerCandidate(equal_depth, { 0.75f, 20u });
    CHECK(equal_depth.nearest_owner == 10u && equal_depth.secondary_owner == 20u);
    CHECK(ResolveExcludedShadowDepth(equal_depth, 10u).depth == 0.75f);
    CHECK(ResolveExcludedShadowDepth(equal_depth, 20u).depth == 0.75f);
}

static void TestInvalidLayerDataIsExplicit()
{
    ShadowDepthLayers layers;
    CHECK(!InsertShadowLayerCandidate(layers, { 0.2f, kInvalidShadowOwnerId }));
    CHECK(!InsertShadowLayerCandidate(layers, { -0.1f, 10u }));
    CHECK(!InsertShadowLayerCandidate(layers, { 1.1f, 10u }));
    CHECK(!InsertShadowLayerCandidate(layers, { NAN, 10u }));
    CHECK(!InsertShadowLayerCandidate(layers, { 0.0f, 10u }));
    CHECK(ValidateShadowDepthLayers(layers) == ShadowDepthValidity::Empty);

    ShadowDepthLayers owned_zero;
    owned_zero.nearest_owner = 10u;
    CHECK(ValidateShadowDepthLayers(owned_zero) == ShadowDepthValidity::Invalid);
    CHECK(ResolveExcludedShadowDepth(owned_zero, 10u).validity == ShadowDepthValidity::Invalid);

    ShadowDepthLayers nearest_without_owner;
    nearest_without_owner.nearest_depth = 0.8f;
    CHECK(ValidateShadowDepthLayers(nearest_without_owner) == ShadowDepthValidity::Invalid);

    ShadowDepthLayers duplicate_owner;
    duplicate_owner.nearest_depth = 0.9f;
    duplicate_owner.nearest_owner = 10u;
    duplicate_owner.secondary_depth = 0.4f;
    duplicate_owner.secondary_owner = 10u;
    CHECK(ValidateShadowDepthLayers(duplicate_owner) == ShadowDepthValidity::Invalid);

    ShadowDepthLayers secondary_without_nearest;
    secondary_without_nearest.secondary_depth = 0.4f;
    secondary_without_nearest.secondary_owner = 20u;
    CHECK(ValidateShadowDepthLayers(secondary_without_nearest) == ShadowDepthValidity::Invalid);

    ShadowDepthLayers secondary_nearer_than_nearest;
    secondary_nearer_than_nearest.nearest_depth = 0.4f;
    secondary_nearer_than_nearest.nearest_owner = 10u;
    secondary_nearer_than_nearest.secondary_depth = 0.9f;
    secondary_nearer_than_nearest.secondary_owner = 20u;
    CHECK(ValidateShadowDepthLayers(secondary_nearer_than_nearest) == ShadowDepthValidity::Invalid);
    CHECK(ResolveExcludedShadowDepth(secondary_nearer_than_nearest, 10u).validity == ShadowDepthValidity::Invalid);
}

static void TestCombinedSceneAndCardLayerResolution()
{
    ShadowDepthLayers cards;
    InsertShadowLayerCandidate(cards, { 0.85f, 10u }); // own card nearest
    InsertShadowLayerCandidate(cards, { 0.70f, 20u }); // other card

    // Receiver 10 skips own 0.85 card, still sees other card at 0.70.
    auto r = ResolveCombinedCardShadowDepth(0.40f, cards, 10u);
    CHECK(r.validity == ShadowDepthValidity::Valid && r.depth == 0.70f);
    // Receiver 20 skips own 0.70 card, sees receiver 10's card at 0.85.
    r = ResolveCombinedCardShadowDepth(0.40f, cards, 20u);
    CHECK(r.validity == ShadowDepthValidity::Valid && r.depth == 0.85f);
    // Unassigned receiver gets nearest card 0.85.
    r = ResolveCombinedCardShadowDepth(0.40f, cards, 0u);
    CHECK(r.validity == ShadowDepthValidity::Valid && r.depth == 0.85f);
    // Ordinary scene caster nearer than cards still wins.
    r = ResolveCombinedCardShadowDepth(0.95f, cards, 10u);
    CHECK(r.validity == ShadowDepthValidity::Valid && r.depth == 0.95f);

    ShadowDepthLayers own_only;
    InsertShadowLayerCandidate(own_only, { 0.80f, 10u });
    // Own card only: scene caster behind it must still occlude receiver 10.
    r = ResolveCombinedCardShadowDepth(0.50f, own_only, 10u);
    CHECK(r.validity == ShadowDepthValidity::Valid && r.depth == 0.50f);
    // Own card only + no scene caster => empty (receiver is lit).
    r = ResolveCombinedCardShadowDepth(0.0f, own_only, 10u);
    CHECK(r.validity == ShadowDepthValidity::Empty && r.depth == 0.0f);
    // Empty cards + scene depth.
    r = ResolveCombinedCardShadowDepth(0.60f, ShadowDepthLayers{}, 10u);
    CHECK(r.validity == ShadowDepthValidity::Valid && r.depth == 0.60f);
    // Invalid scene depth / invalid layers must propagate.
    CHECK(ResolveCombinedCardShadowDepth(NAN, cards, 10u).validity == ShadowDepthValidity::Invalid);
    CHECK(ResolveCombinedCardShadowDepth(1.5f, cards, 10u).validity == ShadowDepthValidity::Invalid);
    ShadowDepthLayers broken;
    broken.nearest_depth = 0.8f;
    broken.nearest_owner = 10u;
    broken.secondary_depth = 0.4f;
    broken.secondary_owner = 10u;
    CHECK(ResolveCombinedCardShadowDepth(0.5f, broken, 10u).validity == ShadowDepthValidity::Invalid);
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowExclusionContract"));
    TestEmptyAndReversedDepthResolution();
    TestInsertionOrderDoesNotChangeLayerMeaning();
    TestSameOwnerFragmentsAndEqualDepths();
    TestInvalidLayerDataIsExplicit();
    TestCombinedSceneAndCardLayerResolution();

    if (g_fail)
    {
        GLogError(u8"=== TestCardShadowExclusionContract: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestCardShadowExclusionContract: 全部测试通过 ===");
    return 0;
}
