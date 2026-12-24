#include <hgl/ecs/support/render/WorldRenderData.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <cmath>
#include <limits>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int checks = 0;
    int failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"InstanceWorldPolicy FAIL: %s", what);
        }
        return ok;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestInstanceWorldPolicy"));
    GLogInfo(u8"=== sc-policy: world-owned instance HISM/culling policy ===");

    WorldRenderData world_a;
    WorldRenderData world_b;
    InstanceWorldPolicy &policy_a = world_a.InstancePolicy();
    InstanceWorldPolicy &policy_b = world_b.InstancePolicy();

    const InstanceSmallObjectCullingConfig &initial = policy_a.GetSmallObjectCulling();
    Check(!initial.color_enabled && !initial.shadow_enabled
          && initial.color_min_projected_pixels == 0.0f
          && initial.shadow_min_shadow_pixels == 0.0f,
          "small-object culling defaults disabled in world policy");
    Check(policy_a.IsHISMEnabled() && policy_a.GetCullingStats().nodes_visited == 0u,
          "HISM defaults enabled and stats start empty");

    InstanceSmallObjectCullingConfig color_only{};
    color_only.color_enabled = true;
    color_only.color_min_projected_pixels = 12.0f;
    Check(policy_a.SetSmallObjectCulling(color_only)
          && policy_a.GetSmallObjectCulling().color_enabled
          && !policy_a.GetSmallObjectCulling().shadow_enabled
          && policy_b.GetSmallObjectCulling().color_enabled == false,
          "valid color-only threshold applies only to its world");

    InstanceSmallObjectCullingConfig invalid = color_only;
    invalid.color_min_projected_pixels = 0.0f;
    Check(!policy_a.SetSmallObjectCulling(invalid)
          && policy_a.GetSmallObjectCulling().color_min_projected_pixels == 12.0f,
          "zero color threshold rejected while previous policy stays intact");
    invalid.color_min_projected_pixels = std::numeric_limits<float>::quiet_NaN();
    Check(!policy_a.SetSmallObjectCulling(invalid), "NaN color threshold rejected");
    invalid.color_min_projected_pixels = std::numeric_limits<float>::infinity();
    Check(!policy_a.SetSmallObjectCulling(invalid), "infinite color threshold rejected");
    invalid.color_enabled = false;
    invalid.shadow_enabled = true;
    invalid.shadow_min_shadow_pixels = -1.0f;
    Check(!policy_a.SetSmallObjectCulling(invalid), "negative shadow threshold rejected");

    InstanceSmallObjectCullingConfig both{};
    both.color_enabled = true;
    both.color_min_projected_pixels = 8.0f;
    both.shadow_enabled = true;
    both.shadow_min_shadow_pixels = 20.0f;
    Check(policy_a.SetSmallObjectCulling(both)
          && policy_a.GetSmallObjectCulling().color_enabled
          && policy_a.GetSmallObjectCulling().shadow_enabled
          && std::fabs(policy_a.GetSmallObjectCulling().color_min_projected_pixels - 8.0f) < 1e-6f
          && std::fabs(policy_a.GetSmallObjectCulling().shadow_min_shadow_pixels - 20.0f) < 1e-6f,
          "color and shadow thresholds remain independent");

    policy_a.SetHISMEnabled(false);
    Check(!policy_a.IsHISMEnabled() && policy_b.IsHISMEnabled(),
          "HISM toggle is world-scoped");
    policy_a.MutableCullingStats().nodes_visited = 7u;
    policy_a.MutableCullingStats().instances_culled = 3u;
    policy_a.ResetCullingStats();
    Check(policy_a.GetCullingStats().nodes_visited == 0u
          && policy_a.GetCullingStats().instances_culled == 0u
          && policy_b.GetCullingStats().nodes_visited == 0u,
          "statistics reset is world-scoped and isolated");

    scene::ssbo::InstanceTransformBatchConfig world_world{};
    world_world.orientation = scene::ssbo::InstanceOrientationMode::World;
    world_world.size = scene::ssbo::InstanceSizeMode::World;
    scene::ssbo::InstanceTransformBatchConfig fixed_world = world_world;
    fixed_world.size = scene::ssbo::InstanceSizeMode::FixedPixelSize;
    scene::ssbo::InstanceTransformBatchConfig billboard_world = world_world;
    billboard_world.orientation = scene::ssbo::InstanceOrientationMode::FaceCameraLocalY;

    Check(InstanceWorldPolicy::SupportsShadowCasting(world_world)
          && !InstanceWorldPolicy::SupportsShadowCasting(fixed_world)
          && !InstanceWorldPolicy::SupportsShadowCasting(billboard_world),
          "world-space opaque shadow eligibility excludes fixed-pixel billboard");
    Check(InstanceWorldPolicy::SupportsReferenceViewShadowCasting(billboard_world)
          && !InstanceWorldPolicy::SupportsReferenceViewShadowCasting(fixed_world)
          && !InstanceWorldPolicy::SupportsReferenceViewShadowCasting(world_world),
          "reference-view shadow eligibility excludes fixed-pixel and world opaque");
    Check(InstanceWorldPolicy::SupportsProjectionCulling(world_world)
          && InstanceWorldPolicy::SupportsProjectionCulling(billboard_world)
          && !InstanceWorldPolicy::SupportsProjectionCulling(fixed_world),
          "projection culling excludes FixedPixelSize but allows world-sized modes");

    if (failed == 0)
    {
        GLogInfo(u8"=== TestInstanceWorldPolicy: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestInstanceWorldPolicy: %d checks, %d failed ===", checks, failed);
    return 1;
}
