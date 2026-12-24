#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/components/ModelCollisionProxyComponent.h>
#include <hgl/ecs/components/RigidBodyComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/systems/tick/JoltPhysicsInstall.h>
#include <hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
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
            GLogError(u8"SplinePhysicsChain FAIL: %s", what);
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

    SplineMeshComponent *AttachSpline(Entity *entity, const uint32_t sections = 4u)
    {
        SplineMeshComponent *component =
            entity ? entity->AddComponent<SplineMeshComponent>() : nullptr;
        if (!component)
            return nullptr;
        component->curve = MakeLine(2.0f);
        component->section_count = sections;
        component->SetSourceBounds(math::Vector3f(0.2f, -0.5f, -0.2f),
                                   math::Vector3f(1.2f, 0.5f, 0.4f));
        return component;
    }

    class TrackingSink final : public System, public ICollisionProxySink
    {
    public:
        bool fail = false;
        int calls = 0;
        CollisionProxyApplyResult last = CollisionProxyApplyResult::Applied;

        explicit TrackingSink(const char *name) : System(name) {}

        CollisionProxyApplyResult OnCollisionProxyUpdated(Entity *entity) override
        {
            (void)entity;
            ++calls;
            last = fail ? CollisionProxyApplyResult::ShapeCreationFailed
                        : CollisionProxyApplyResult::Applied;
            return last;
        }
    };

    struct JoltWorld
    {
        ECSGameplayContext world;
        std::shared_ptr<JoltPhysicsSystem> physics;
        SplineMeshBakeSystem *bake = nullptr;

        explicit JoltWorld(const char *name) : world(name)
        {
            world.SetActive(true);
            world.RegisterSystem<TransformSystem>();
            bake = world.RegisterSystem<SplineMeshBakeSystem>().get();
            if (bake)
                bake->SetWorld(&world);
            physics = InstallJoltPhysics(&world);
        }

        ~JoltWorld()
        {
            if (physics)
                physics->Shutdown();
        }
    };
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplinePhysicsChain"));
    GLogInfo(u8"=== sc-phys: Spline collision to Jolt backend chain ===");

    // CPU no-GPU/no-backend -> proxy ready; late sink attaches and retries.
    {
        ECSGameplayContext world("SplinePhysNoBackend");
        world.SetActive(true);
        world.RegisterSystem<TransformSystem>();
        auto bake = world.RegisterSystem<SplineMeshBakeSystem>();
        if (bake)
            bake->SetWorld(&world);
        Check(bake != nullptr, "CPU world registers Spline bake system");

        Entity *entity = world.CreateEntity<Entity>("NoBackendOwner");
        const TransformID tf = entity
            ? world.Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static)
            : INVALID_TRANSFORM_ID;
        TransformAccessor ta = world.Spatial().GetTransform(tf);
        if (ta.IsValid())
            ta.SetLocalScale(glm::vec3(1.0f));
        SplineMeshComponent *component = AttachSpline(entity);
        Check(entity && ta.IsValid() && component, "CPU fixture created");
        if (entity && component && bake)
        {
            world.Tick(0.016f);
            const ModelCollisionProxyComponent *proxy = GetModelCollisionProxy(entity);
            const uint64_t first_rev = component->collision_revision;
            Check(proxy && proxy->GetBodyCount() == 4u
                  && first_rev != 0u && bake->GetCollisionSegmentCount() == 4u
                  && bake->GetLocalBakeCount() == 1u,
                  "no-GPU/no-sink world publishes CPU proxy and confirmed revision");
            const SplineLocalCacheSnapshot *local = bake->GetLocalSnapshot(entity->GetEntityID());
            Check(local != nullptr && local->bindings.GetCount() == 1,
                  "CPU collision consumes local binding snapshot");

            // Late attached sink receives existing proxy state; failure retries next tick.
            auto sink_holder = world.RegisterSystem<TrackingSink>("LateFailSink");
            TrackingSink *late_sink = sink_holder.get();
            if (late_sink)
                late_sink->fail = true;
            world.Tick(0.016f);
            Check(late_sink && late_sink->calls >= 1 && late_sink->fail
                  && component->collision_revision == first_rev
                  && bake->GetCollisionSegmentCount() == 4u,
                  "late failing sink keeps previous confirmed state for retry");
            if (late_sink)
                late_sink->fail = false;
            const int before = late_sink ? late_sink->calls : 0;
            world.Tick(0.016f);
            Check(late_sink && late_sink->calls > before && !late_sink->fail
                  && component->collision_revision == first_rev,
                  "late sink retry confirms already-published proxy");

            // Partial failure across two sinks does not advance revision; recovery does.
            auto second_holder = world.RegisterSystem<TrackingSink>("PartialFailSink");
            TrackingSink *second_sink = second_holder.get();
            if (second_sink)
                second_sink->fail = true;
            component->collision_width_scale = 2.0f;
            world.Tick(0.016f);
            Check(late_sink && second_sink
                  && late_sink->last == CollisionProxyApplyResult::Applied
                  && second_sink->last == CollisionProxyApplyResult::ShapeCreationFailed
                  && component->collision_revision == first_rev
                  && bake->GetCollisionSegmentCount() == 4u,
                  "partial multi-sink failure keeps old confirmed revision/count");
            if (second_sink)
                second_sink->fail = false;
            world.Tick(0.016f);
            Check(second_sink && second_sink->last == CollisionProxyApplyResult::Applied
                  && component->collision_revision != first_rev
                  && bake->GetCollisionSegmentCount() == 4u,
                  "all-sink recovery advances collision revision");
        }
    }

    // Real Jolt backend: collision proxy becomes a queryable body, host scale change
    // never rebakes or rebuilds local hulls, and next physics boundary sees scaled shape.
    {
        JoltWorld fixture("SplinePhysJolt");
        Check(fixture.physics != nullptr && fixture.bake != nullptr,
              "Jolt fixture initialized");
        if (fixture.physics && fixture.bake)
        {
            Entity *entity = fixture.world.CreateEntity<Entity>("JoltSplineOwner");
            const TransformID tf = fixture.world.Spatial().CreateTransform(
                entity->GetEntityID(), Mobility::Static);
            TransformAccessor ta = fixture.world.Spatial().GetTransform(tf);
            SplineMeshComponent *component = AttachSpline(entity, 2u);
            RigidBodyComponent *rb = entity
                ? entity->AddComponent<RigidBodyComponent>() : nullptr;
            if (rb)
                rb->motion_type = BodyMotionType::Static;
            Check(entity && ta.IsValid() && component && rb, "Jolt Spline fixture created");
            if (entity && component && rb)
            {
                fixture.world.Tick(0.016f);
                const ModelCollisionProxyComponent *proxy = GetModelCollisionProxy(entity);
                const uint64_t first_rev = component->collision_revision;
                const uint64_t bake_count = fixture.bake->GetLocalBakeCount();
                Check(proxy && proxy->GetBodyCount() == 2u
                      && first_rev != 0u && bake_count == 1u
                      && rb->IsValidBody(),
                      "world tick feeds Spline collision proxy into Jolt");
                const uint32_t first_body = rb->jolt_body_id;
                const math::Vector3f center =
                    proxy && proxy->GetBodyCount() > 0 ? proxy->GetBody(0)->local_center
                                                       : math::Vector3f(0.0f);
                PhysicsRaycastHit hit{};
                Check(fixture.physics->Raycast(
                          math::Vector3f(center.x, center.y, 5.0f),
                          math::Vector3f(0.0f, 0.0f, -1.0f), 20.0f, hit)
                      && hit.entity_id == entity->GetEntityID(),
                      "Spline hull is ray-queryable through Jolt after tick");

                const SplineLocalCacheSnapshot *local_before =
                    fixture.bake->GetLocalSnapshot(entity->GetEntityID());
                const math::Vector3f center_before = center;
                ta.SetLocalScale(glm::vec3(2.0f));
                fixture.world.Tick(0.016f);
                const SplineLocalCacheSnapshot *local_after =
                    fixture.bake->GetLocalSnapshot(entity->GetEntityID());
                const math::Vector3f center_after =
                    proxy && proxy->GetBodyCount() > 0 ? proxy->GetBody(0)->local_center
                                                       : math::Vector3f(0.0f);
                Check(local_before && local_after && local_before == local_after
                      && fixture.bake->GetLocalBakeCount() == bake_count
                      && std::fabs(center_after.x - center_before.x) < 1e-5f
                      && std::fabs(center_after.y - center_before.y) < 1e-5f
                      && std::fabs(center_after.z - center_before.z) < 1e-5f
                      && component->collision_revision == first_rev,
                      "host scale change keeps local curve/hull and collision revision");
                Check(rb->IsValidBody() && rb->jolt_body_id != first_body,
                      "host scale change rebuilds Jolt shape without rebuilding proxy");
                PhysicsRaycastHit scaled_hit{};
                Check(fixture.physics->Raycast(
                          math::Vector3f(center_after.x, center_after.y, 8.0f),
                          math::Vector3f(0.0f, 0.0f, -1.0f), 30.0f, scaled_hit)
                      && scaled_hit.entity_id == entity->GetEntityID()
                      && scaled_hit.distance < 7.5f,
                      "scaled Jolt shape is observed on the next physics boundary");

                component->enable_collision = false;
                fixture.world.Tick(0.016f);
                PhysicsRaycastHit removed_hit{};
                Check(component->collision_revision == 0u
                      && !rb->IsValidBody()
                      && !fixture.physics->Raycast(
                          math::Vector3f(center_after.x, center_after.y, 8.0f),
                          math::Vector3f(0.0f, 0.0f, -1.0f), 30.0f, removed_hit),
                      "disabled Spline collision removes backend body and clears revision");
            }
        }
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== TestSplinePhysicsChain: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestSplinePhysicsChain: %d checks, %d failed ===", checks, failed);
    return 1;
}
