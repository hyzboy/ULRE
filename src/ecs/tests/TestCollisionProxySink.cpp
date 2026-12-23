#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/components/ModelCollisionProxyComponent.h>
#include <hgl/ecs/components/RigidBodyComponent.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/ecs/systems/tick/JoltPhysicsInstall.h>
#include <hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyInterface.h>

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
            GLogError(u8"CollisionProxySink FAIL: %s", what);
        }
        return ok;
    }

    class RetrySink final : public System, public ICollisionProxySink
    {
    public:
        bool fail = true;
        int calls = 0;
        CollisionProxyApplyResult last = CollisionProxyApplyResult::Applied;

        RetrySink() : System("RetrySink") {}

        CollisionProxyApplyResult OnCollisionProxyUpdated(Entity *entity) override
        {
            (void)entity;
            ++calls;
            last = fail ? CollisionProxyApplyResult::BodyCreationFailed
                        : CollisionProxyApplyResult::Applied;
            return last;
        }
    };
}

int main()
{
    logger::InitLogger(OS_TEXT("TestCollisionProxySink"));
    GLogInfo(u8"=== sc-psink: collision backend result contract ===");

    // Jolt candidate-first update: invalid replacement keeps the previous body.
    {
        ECSGameplayContext world("SinkJoltWorld");
        auto physics = InstallJoltPhysics(&world);
        if (!Check(physics != nullptr, "Jolt physics installed"))
            return 1;

        Entity *entity = world.CreateEntity<Entity>("JoltCandidateEntity");
        world.Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static);
        auto *proxy = entity->AddComponent<ModelCollisionProxyComponent>();
        proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(1.0f));
        auto *rb = entity->AddComponent<RigidBodyComponent>();
        rb->motion_type = BodyMotionType::Static;

        Check(physics->OnCollisionProxyUpdated(entity) == CollisionProxyApplyResult::Applied,
              "valid proxy applies");
        const uint32_t first_id = rb->jolt_body_id;
        JPH::BodyInterface *bi = physics->GetJoltBodyInterface();
        Check(rb->IsValidBody() && bi && bi->IsAdded(JPH::BodyID(first_id)),
              "first body is added to Jolt");

        proxy->ClearBodies();
        ModelCollisionBody invalid;
        invalid.shape = ModelCollisionShape::ConvexHull;
        invalid.hull_vertex_count = 0u;
        proxy->bodies.Add(invalid);
        const CollisionProxyApplyResult bad = physics->OnCollisionProxyUpdated(entity);
        Check(!IsCollisionProxyApplySuccess(bad), "invalid candidate reports failure");
        Check(rb->IsValidBody() && rb->jolt_body_id == first_id
              && bi && bi->IsAdded(JPH::BodyID(first_id)),
              "failed replacement keeps the previous valid Jolt body");

        proxy->ClearBodies();
        proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(2.0f));
        Check(physics->OnCollisionProxyUpdated(entity) == CollisionProxyApplyResult::Applied,
              "valid replacement applies after failure");
        const uint32_t second_id = rb->jolt_body_id;
        Check(second_id != first_id && bi && bi->IsAdded(JPH::BodyID(second_id)),
              "successful replacement publishes the new body");

        proxy->ClearBodies();
        const CollisionProxyApplyResult removed = physics->OnCollisionProxyUpdated(entity);
        Check(removed == CollisionProxyApplyResult::Removed,
              "empty proxy is a successful removal");
        Check(!rb->IsValidBody() && rb->jolt_body_id == 0xFFFFFFFFu,
              "empty proxy removes the backend body reference");

        proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(1.0f));
        Check(physics->CreateOrUpdateBody(entity) != 0xFFFFFFFFu && rb->IsValidBody(),
              "public create/update wrapper still materializes a valid body");
        // Detach the rigid body while the backend is still alive.
        world.DestroyEntity(entity);
        physics->Shutdown();
    }

    // Spline collision retries after a backend failure and does not publish success.
    {
        ECSGameplayContext world("SinkRetryWorld");
        world.SetActive(true);
        Check(world.RegisterSystem<TransformSystem>() != nullptr, "retry world transform system");
        auto bake = world.RegisterSystem<SplineMeshBakeSystem>();
        if (bake)
            bake->SetWorld(&world);
        auto sink_holder = world.RegisterSystem<RetrySink>();
        RetrySink *sink = sink_holder.get();
        if (!Check(bake != nullptr && sink != nullptr, "retry world bake and sink registered"))
            return 1;

        Entity *entity = world.CreateEntity<Entity>("RetryOwner");
        auto *proxy = entity->AddComponent<ModelCollisionProxyComponent>();
        proxy->AddBox(math::Vector3f(0.0f), math::Vector3f(0.25f));
        auto *component = entity->AddComponent<SplineMeshComponent>();
        math::Vector3f points[2] = { math::Vector3f(0.0f), math::Vector3f(0.0f, 2.0f, 0.0f) };
        component->curve = curve::MakePolylineCurve(points, 2u, false);
        component->section_count = 4u;
        component->SetSourceBounds(math::Vector3f(-0.5f), math::Vector3f(0.5f));

        world.Tick(0.016f);
        Check(sink->calls == 1 && sink->last == CollisionProxyApplyResult::BodyCreationFailed,
              "failing backend receives the first collision update");
        Check(component->collision_revision == 0u && bake->GetCollisionSegmentCount() == 0u,
              "backend failure does not publish collision revision or segment count");
        Check(proxy->GetBodyCount() == 5u, "CPU candidate remains available after backend failure");

        sink->fail = false;
        world.Tick(0.016f);
        Check(sink->calls == 2 && sink->last == CollisionProxyApplyResult::Applied,
              "next tick retries the same pending collision state");
        Check(component->collision_revision != 0u && bake->GetCollisionSegmentCount() == 4u,
              "recovered backend publishes the collision revision");

        const uint64_t published = component->collision_revision;
        sink->fail = true;
        component->enable_collision = false;
        world.Tick(0.016f);
        Check(proxy->GetBodyCount() == 1u && component->collision_revision == published,
              "failed removal keeps old published revision");
        sink->fail = false;
        world.Tick(0.016f);
        Check(component->collision_revision == 0u && proxy->GetBodyCount() == 1u,
              "retried removal clears revision and preserves foreign body");
        Check(bake->GetCollisionSegmentCount() == 0u, "recovered removal clears segment count");
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== TestCollisionProxySink: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestCollisionProxySink: %d checks, %d failed ===", checks, failed);
    return 1;
}
