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

static void TestResolutionMatrix()
{
    ShadowDepthLayers layers;
    CHECK(InsertShadowLayerCandidate(layers, { 0.2f, 11u }));
    CHECK(InsertShadowLayerCandidate(layers, { 0.6f, 22u }));
    CHECK(!InsertShadowLayerCandidate(layers, { 0.4f, 11u }));
    CHECK(layers.nearest_owner == 11u && layers.nearest_depth == 0.2f);
    CHECK(layers.secondary_owner == 22u && layers.secondary_depth == 0.6f);

    // Own nearest layer is skipped; another caster behind it remains active.
    CHECK(ResolveExcludedShadowDepth(layers, 11u) == 0.6f);
    // Other receivers keep the nearest layer, including the owner of the second.
    CHECK(ResolveExcludedShadowDepth(layers, 22u) == 0.2f);
    CHECK(ResolveExcludedShadowDepth(layers, 33u) == 0.2f);
    // Zero-init/unassigned material rows must not be excluded by any caster.
    CHECK(ResolveExcludedShadowDepth(layers, kInvalidShadowOwnerId) == 0.2f);

    ShadowDepthLayers own_only;
    CHECK(InsertShadowLayerCandidate(own_only, { 0.3f, 11u }));
    CHECK(ResolveExcludedShadowDepth(own_only, 11u) == 1.0f);
    CHECK(ResolveExcludedShadowDepth(own_only, 22u) == 0.3f);
}

static void TestInsertionOrderDoesNotChangeLayerMeaning()
{
    const ShadowDepthCandidate candidates[] = {
        { 0.55f, 50u }, { 0.15f, 10u }, { 0.30f, 30u }, { 0.10f, 10u },
        { 0.20f, 20u }, { 0.45f, 40u }, { 0.05f, 10u }, { 0.70f, 60u }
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
        CHECK(layers.nearest_owner == 10u && layers.nearest_depth == 0.05f);
        CHECK(layers.secondary_owner == 20u && layers.secondary_depth == 0.20f);
        CHECK(ResolveExcludedShadowDepth(layers, 10u) == 0.20f);
        CHECK(ResolveExcludedShadowDepth(layers, 20u) == 0.05f);
    }
}

static void TestRealOwnedFragmentsDoNotReplaceAnotherOwner()
{
    ShadowDepthLayers layers;
    InsertShadowLayerCandidate(layers, { 0.10f, 10u });
    InsertShadowLayerCandidate(layers, { 0.20f, 10u });
    InsertShadowLayerCandidate(layers, { 0.50f, 20u });
    CHECK(layers.nearest_owner == 10u && layers.secondary_owner == 20u);
    CHECK(ResolveExcludedShadowDepth(layers, 10u) == 0.50f);
    CHECK(ResolveExcludedShadowDepth(layers, 20u) == 0.10f);

    // Equal depths still keep distinct owners separable.
    ShadowDepthLayers equal_depth;
    InsertShadowLayerCandidate(equal_depth, { 0.25f, 10u });
    InsertShadowLayerCandidate(equal_depth, { 0.25f, 20u });
    CHECK(equal_depth.nearest_owner == 10u && equal_depth.secondary_owner == 20u);
    CHECK(ResolveExcludedShadowDepth(equal_depth, 10u) == 0.25f);
}

static void TestInvalidInputFailsClosed()
{
    ShadowDepthLayers layers;
    CHECK(!InsertShadowLayerCandidate(layers, { 0.2f, kInvalidShadowOwnerId }));
    CHECK(!InsertShadowLayerCandidate(layers, { -0.1f, 10u }));
    CHECK(!InsertShadowLayerCandidate(layers, { 1.1f, 10u }));
    CHECK(!InsertShadowLayerCandidate(layers, { NAN, 10u }));
    CHECK(!layers.nearest_valid());

    ShadowDepthLayers invalid;
    invalid.nearest_depth = 0.1f;
    invalid.nearest_owner = 10u;
    invalid.secondary_depth = 0.05f;
    invalid.secondary_owner = 20u;
    CHECK(!invalid.secondary_valid());
    CHECK(ResolveExcludedShadowDepth(invalid, 10u) == 1.0f);
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCardShadowExclusionContract"));
    TestResolutionMatrix();
    TestInsertionOrderDoesNotChangeLayerMeaning();
    TestRealOwnedFragmentsDoNotReplaceAnotherOwner();
    TestInvalidInputFailsClosed();

    if (g_fail)
    {
        GLogError(u8"=== TestCardShadowExclusionContract: %d 项判据失败 ===", g_fail);
        return 1;
    }
    GLogInfo(u8"=== TestCardShadowExclusionContract: 全部测试通过 ===");
    return 0;
}
