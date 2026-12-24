#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>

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
            GLogError(u8"SplineLocalCache FAIL: %s", what);
        }
        return ok;
    }

    curve::CurveData MakeLine(const float length)
    {
        math::Vector3f points[2] = {
            math::Vector3f(0.0f, 0.0f, 0.0f),
            math::Vector3f(0.0f, length, 0.0f)
        };
        return curve::MakePolylineCurve(points, 2u, false);
    }

    SplineMeshComponent *AttachCurve(ECSGameplayContext &world, Entity *entity,
                                     const float length, const uint32_t sections,
                                     const float source_extent)
    {
        SplineMeshComponent *component = entity ? entity->AddComponent<SplineMeshComponent>() : nullptr;
        if (!component)
            return nullptr;
        component->curve = MakeLine(length);
        component->bake_mode = SplineBakeMode::Curve3D;
        component->forward_axis = curve::SplineForwardAxis::Y;
        component->section_count = sections;
        component->SetSourceBounds(math::Vector3f(-source_extent), math::Vector3f(source_extent));
        return component;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplineLocalCache"));
    GLogInfo(u8"=== sc-local: world-local immutable Spline cache and bounds ===");

    ECSGameplayContext world("SplineLocalCacheWorld");
    world.SetActive(true);
    world.RegisterSystem<TransformSystem>();
    auto bake = world.RegisterSystem<SplineMeshBakeSystem>();
    if (!Check(bake != nullptr, "bake system registered"))
        return 1;
    bake->SetWorld(&world);

    Entity *e1 = world.CreateEntity<Entity>("SingleA");
    const TransformID tf1 = world.Spatial().CreateTransform(e1->GetEntityID(), Mobility::Static);
    TransformAccessor ta1 = world.Spatial().GetTransform(tf1);
    SplineMeshComponent *single = AttachCurve(world, e1, 2.0f, 4u, 1.0f);
    Check(single != nullptr && ta1.IsValid(), "single component and transform created");

    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local1 = bake->GetLocalSnapshot(e1->GetEntityID());
    const SplineLocalCurveSnapshot *curve1 =
        local1 && local1->bindings.GetCount() > 0 ? local1->bindings[0].curve : nullptr;
    Check(local1 && local1->valid && local1->drawable
          && local1->cpu_revision == single->requested_revision
          && local1->section_count == 4u && local1->instance_count == 1u
          && local1->bindings.GetCount() == 1,
          "local single snapshot publishes valid local curve binding");
    Check(local1 && local1->bindings[0].valid && local1->bindings[0].curve == curve1
          && local1->bindings[0].local_transform == glm::mat4(1.0f),
          "single binding defaults to an independent identity local transform");
    Check(curve1 && curve1->valid && curve1->sections.GetCount() == 4,
          "local curve entry stores only immutable local sections");
    Check(local1 && local1->bindings[0].mapping.valid && local1->bindings[0].mapping.has_bounds
          && local1->has_bounds && local1->bounds_min.y <= 0.0f && local1->bounds_max.y >= 2.0f,
          "mapping binding derives conservative local bounds");
    Check(bake->GetLocalBakeCount() == 1u && bake->GetLocalCacheEntryCount() == 1u,
          "first local cache entry baked exactly once");
    const uint64_t local_entry_serial = curve1 ? curve1->serial : 0u;
    const uint64_t local_view_serial = local1 ? local1->serial : 0u;

    // Host transform changes never enter the local cache.
    ta1.SetLocalPosition(glm::vec3(10.0f, 20.0f, 30.0f));
    ta1.SetLocalScale(glm::vec3(2.0f));
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local1_moved = bake->GetLocalSnapshot(e1->GetEntityID());
    Check(local1_moved == local1 && local1_moved
          && local1_moved->bindings[0].curve == curve1
          && local1_moved->serial == local_view_serial,
          "host movement/scale reuses the same immutable local view and curve reference");
    Check(bake->GetLocalBakeCount() == 1u && bake->GetLocalCacheEntryCount() == 1u
          && curve1 && curve1->serial == local_entry_serial,
          "host transform changes perform zero local rebakes");
    Check(curve1 && std::fabs(curve1->sections[0].start_position.x) < 1e-5f,
          "local sections stay unmodified in local space");

    // Invalid host transform is rejected and clears the published local view.
    ta1.SetLocalScale(glm::vec3(2.0f, 1.0f, 2.0f));
    bake->Update(0.0f);
    Check(single->status_reason == SplineMeshStatusReason::UnsupportedTransform
          && bake->GetLocalSnapshot(e1->GetEntityID()) == nullptr,
          "unsupported host transform rejects presentation");
    ta1.SetLocalScale(glm::vec3(1.0f));
    ta1.SetLocalPosition(glm::vec3(0.0f));
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local1_restored_after_invalid = bake->GetLocalSnapshot(e1->GetEntityID());
    Check(local1_restored_after_invalid && local1_restored_after_invalid->bindings[0].curve == curve1
          && bake->GetLocalBakeCount() == 1u,
          "restored host transform reuses cached curve without rebake");
    local1 = local1_restored_after_invalid;

    // Same curve/params/source bounds share one cache entry across entities.
    Entity *e2 = world.CreateEntity<Entity>("SingleShared");
    world.Spatial().CreateTransform(e2->GetEntityID(), Mobility::Static);
    SplineMeshComponent *shared_component = AttachCurve(world, e2, 2.0f, 4u, 1.0f);
    Check(shared_component != nullptr, "second single component created");
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local2 = bake->GetLocalSnapshot(e2->GetEntityID());
    Check(local2 && local2->valid && local2->bindings.GetCount() == 1
          && local2->bindings[0].curve == curve1,
          "identical world-local curve references the same immutable cache entry");
    Check(bake->GetLocalBakeCount() == 1u && bake->GetLocalCacheEntryCount() == 1u,
          "reference reuse performs no duplicate bake");

    // Different source bounds change only the mapping binding: the local curve is shared and not rebaked.
    Entity *e3 = world.CreateEntity<Entity>("SingleBoundsVariant");
    world.Spatial().CreateTransform(e3->GetEntityID(), Mobility::Static);
    SplineMeshComponent *bounds_component = AttachCurve(world, e3, 2.0f, 4u, 2.0f);
    Check(bounds_component != nullptr, "bounds variant component created");
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local3 = bake->GetLocalSnapshot(e3->GetEntityID());
    Check(local3 && local3->valid && local3->bindings[0].curve == curve1
          && local3->bindings[0].mapping.valid
          && local3->bindings[0].mapping.bounds_min.x < local1->bindings[0].mapping.bounds_min.x,
          "different source mapping reuses the local curve and rebinds bounds");
    Check(bake->GetLocalBakeCount() == 1u && bake->GetLocalCacheEntryCount() == 1u,
          "mapping change performs zero local rebake");

    // Section count change invalidates only that component's local view and caches a new entry.
    const uint64_t local3_serial_before = local3 ? local3->serial : 0u;
    const SplineLocalCurveSnapshot *curve3_before = local3 ? local3->bindings[0].curve : nullptr;
    bounds_component->section_count = 6u;
    bounds_component->MarkDirty();
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local3_changed = bake->GetLocalSnapshot(e3->GetEntityID());
    Check(local3_changed && local3_changed->serial != local3_serial_before
          && local3_changed->section_count == 6u
          && local3_changed->bindings[0].curve
          && local3_changed->bindings[0].curve != curve3_before
          && local3_changed->bindings[0].curve->sections.GetCount() == 6,
          "changed section key rebuilds only the affected local view");
    Check(bake->GetLocalBakeCount() == 2u && bake->GetLocalCacheEntryCount() == 2u,
          "section key change adds one cache entry and one bake");
    Check(bake->GetLocalSnapshot(e1->GetEntityID()) == local1
          && local1->bindings[0].curve == curve1,
          "existing local entry remains immutable after peer changes");

    // Mapping delta rebinds bounds without touching the immutable curve entry.
    const SplineLocalCurveSnapshot *curve3_changed = local3_changed->bindings[0].curve;
    const float bounds_before_rebind = local3_changed->bindings[0].mapping.bounds_min.x;
    bounds_component->SetSourceBounds(math::Vector3f(-0.5f), math::Vector3f(0.5f));
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local3_rebound = bake->GetLocalSnapshot(e3->GetEntityID());
    Check(local3_rebound && local3_rebound->bindings[0].curve == curve3_changed
          && local3_rebound->bindings[0].mapping.bounds_min.x > bounds_before_rebind,
          "mapping delta updates binding bounds while keeping the local curve");
    Check(bake->GetLocalBakeCount() == 2u && bake->GetLocalCacheEntryCount() == 2u,
          "mapping-only delta performs zero local rebake");

    // Instanced component reuses shared curve entries; transform changes do not rebake.
    Entity *inst_entity = world.CreateEntity<Entity>("InstancedShared");
    const TransformID inst_tf = world.Spatial().CreateTransform(inst_entity->GetEntityID(), Mobility::Static);
    TransformAccessor inst_accessor = world.Spatial().GetTransform(inst_tf);
    InstancedSplineMeshComponent *instanced =
        inst_entity ? inst_entity->AddComponent<InstancedSplineMeshComponent>() : nullptr;
    Check(instanced != nullptr, "instanced component created");
    instanced->bake_mode = SplineBakeMode::Curve3D;
    instanced->forward_axis = curve::SplineForwardAxis::Y;
    instanced->section_count = 4u;
    instanced->SetSourceBounds(math::Vector3f(-1.0f), math::Vector3f(1.0f));
    instanced->AddInstance(MakeLine(2.0f));
    instanced->AddInstance(MakeLine(2.0f));
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *inst_local = bake->GetInstancedLocalSnapshot(inst_entity->GetEntityID());
    Check(inst_local && inst_local->valid && inst_local->instance_count == 2u
          && inst_local->bindings.GetCount() == 2
          && inst_local->bindings[0].valid && inst_local->bindings[1].valid
          && inst_local->bindings[0].curve == curve1
          && inst_local->bindings[1].curve == curve1
          && inst_local->bindings[0].local_transform == glm::mat4(1.0f)
          && inst_local->bindings[1].local_transform == glm::mat4(1.0f),
          "identical instances share the same local curve reference and identity transform");
    Check(inst_local && inst_local->has_bounds
          && inst_local->bounds_min.y <= 0.0f && inst_local->bounds_max.y >= 2.0f,
          "instanced local view unions local bounds");
    Check(bake->GetLocalBakeCount() == 2u && bake->GetLocalCacheEntryCount() == 2u,
          "instanced cache references perform zero new local bakes");

    inst_accessor.SetLocalPosition(glm::vec3(4.0f, 5.0f, 6.0f));
    inst_accessor.SetLocalRotation(glm::quat(glm::vec3(0.2f, 0.3f, 0.4f)));
    bake->Update(0.0f);
    Check(bake->GetInstancedLocalSnapshot(inst_entity->GetEntityID()) == inst_local
          && inst_local->bindings[0].curve == curve1
          && bake->GetLocalBakeCount() == 2u,
          "instanced host transform change performs zero local rebakes");

    // A third distinct instance curve adds one entry while shared refs stay valid.
    instanced->AddInstance(MakeLine(3.0f));
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *inst_local3 = bake->GetInstancedLocalSnapshot(inst_entity->GetEntityID());
    Check(inst_local3 && inst_local3->instance_count == 3u
          && inst_local3->bindings.GetCount() == 3
          && inst_local3->bindings[0].curve == curve1
          && inst_local3->bindings[1].curve == curve1
          && inst_local3->bindings[2].curve != curve1
          && inst_local3->bindings[2].curve->sections.GetCount() == 4,
          "instanced distinct curve shares old refs and adds a new local entry");
    Check(bake->GetLocalBakeCount() == 3u && bake->GetLocalCacheEntryCount() == 3u,
          "new instanced curve bakes exactly once");

    // Per-instance local transform updates bounds without touching the shared curve entry.
    SplineInstanceItem *third_instance =
        instanced->instances.GetCount() > 2 ? instanced->instances[2] : nullptr;
    Check(third_instance != nullptr, "third instanced item accessible");
    if (third_instance)
    {
        const glm::mat4 translated =
            glm::translate(glm::mat4(1.0f), glm::vec3(5.0f, 0.0f, 0.0f));
        third_instance->local_transform = translated;
        instanced->MarkDirty();
        bake->Update(0.0f);
        const SplineLocalCacheSnapshot *inst_transformed =
            bake->GetInstancedLocalSnapshot(inst_entity->GetEntityID());
        Check(inst_transformed && inst_transformed->valid
              && inst_transformed->instance_count == 3u
              && inst_transformed->bindings[2].local_transform == translated
              && inst_transformed->has_bounds
              && inst_transformed->bounds_max.x > 4.0f
              && bake->GetLocalBakeCount() == 3u
              && bake->GetLocalCacheEntryCount() == 3u,
              "instance local transform updates bounds without rebaking curve");

        third_instance->local_transform =
            glm::scale(glm::mat4(1.0f), glm::vec3(1.0f, 2.0f, 1.0f));
        instanced->MarkDirty();
        bake->Update(0.0f);
        Check(bake->GetInstancedLocalSnapshot(inst_entity->GetEntityID()) == nullptr
              && instanced->status_reason == SplineMeshStatusReason::UnsupportedTransform,
              "invalid instance local transform rejects local view");

        third_instance->local_transform = glm::mat4(1.0f);
        instanced->MarkDirty();
        bake->Update(0.0f);
        const SplineLocalCacheSnapshot *inst_restored =
            bake->GetInstancedLocalSnapshot(inst_entity->GetEntityID());
        Check(inst_restored && inst_restored->valid
              && inst_restored->bindings[2].local_transform == glm::mat4(1.0f)
              && bake->GetLocalBakeCount() == 3u,
              "restored instance local transform reuses cached curve without rebake");
    }

    // Disabled clears the local view; re-enable rebuilds through the shared cache.
    single->enabled = false;
    bake->Update(0.0f);
    Check(bake->GetLocalSnapshot(e1->GetEntityID()) == nullptr,
          "disabled component clears its local view");
    single->enabled = true;
    bake->Update(0.0f);
    const SplineLocalCacheSnapshot *local1_restored = bake->GetLocalSnapshot(e1->GetEntityID());
    Check(local1_restored && local1_restored->valid
          && local1_restored->bindings[0].curve == curve1
          && bake->GetLocalBakeCount() == 3u,
          "re-enabled component restores local cache by reference without rebake");

    // Empty curve produces no local snapshot and does not add cache entries.
    Entity *empty_entity = world.CreateEntity<Entity>("EmptyCurveEntity");
    world.Spatial().CreateTransform(empty_entity->GetEntityID(), Mobility::Static);
    SplineMeshComponent *empty_component =
        empty_entity ? empty_entity->AddComponent<SplineMeshComponent>() : nullptr;
    Check(empty_component != nullptr, "empty curve component created");
    empty_component->section_count = 4u;
    empty_component->SetSourceBounds(math::Vector3f(-0.5f), math::Vector3f(0.5f));
    bake->Update(0.0f);
    Check(bake->GetLocalSnapshot(empty_entity->GetEntityID()) == nullptr
          && bake->GetLocalCacheEntryCount() == 3u
          && bake->GetLocalBakeCount() == 3u,
          "empty curve creates no local cache entry");

    // Removal removes the component view but leaves shared immutable entries intact.
    inst_entity->RemoveComponent<InstancedSplineMeshComponent>();
    bake->Update(0.0f);
    Check(bake->GetInstancedLocalSnapshot(inst_entity->GetEntityID()) == nullptr,
          "removed instanced component view is reaped");
    const SplineLocalCacheSnapshot *final1 = bake->GetLocalSnapshot(e1->GetEntityID());
    Check(final1 == local1_restored && final1
          && final1->bindings[0].curve == curve1,
          "shared local view and cache entry survive removal of another view");

    if (failed == 0)
    {
        GLogInfo(u8"=== TestSplineLocalCache: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestSplineLocalCache: %d checks, %d failed ===", checks, failed);
    return 1;
}
