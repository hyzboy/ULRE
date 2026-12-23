#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/components/ModelCollisionProxyComponent.h>
#include <hgl/ecs/components/RigidBodyComponent.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/ecs/systems/tick/JoltPhysicsInstall.h>
#include <hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyInterface.h>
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
            GLogError(u8"JoltHostScale FAIL: %s", what);
        }
        return ok;
    }

    bool Near(const float a, const float b)
    {
        return std::fabs(a - b) <= 1e-3f;
    }

    struct Fixture
    {
        ECSGameplayContext world;
        std::shared_ptr<JoltPhysicsSystem> physics;
        Entity *entity = nullptr;
        TransformID transform_id = INVALID_TRANSFORM_ID;
        TransformAccessor transform;
        RigidBodyComponent *rb = nullptr;
        ModelCollisionProxyComponent *proxy = nullptr;
        ValueArray<Entity *> owned_entities;

        explicit Fixture(const char *name) : world(name)
        {
            world.SetActive(true);
            world.RegisterSystem<TransformSystem>();
            physics = InstallJoltPhysics(&world);
        }

        ~Fixture()
        {
            for (int i = owned_entities.GetCount() - 1; i >= 0; --i)
                if (owned_entities[i])
                    world.DestroyEntity(owned_entities[i]);
            owned_entities.Clear();
            if (physics)
                physics->Shutdown();
        }

        bool Valid() const { return physics != nullptr; }

        Entity *NewEntity(const char *name)
        {
            Entity *created = world.CreateEntity<Entity>(name);
            if (created)
                owned_entities.Add(created);
            return created;
        }

        Entity *CreateHost(const char *name, const Mobility mobility, const BodyMotionType motion)
        {
            entity = NewEntity(name);
            if (!entity)
                return nullptr;
            transform_id = world.Spatial().CreateTransform(entity->GetEntityID(), mobility);
            transform = world.Spatial().GetTransform(transform_id);
            proxy = entity->AddComponent<ModelCollisionProxyComponent>();
            rb = entity->AddComponent<RigidBodyComponent>();
            if (rb)
                rb->motion_type = motion;
            return (IsValidTransformID(transform_id) && proxy && rb) ? entity : nullptr;
        }

        uint32_t AddBox(const math::Vector3f &center, const math::Vector3f &half, const bool spline)
        {
            if (!proxy)
                return ModelCollisionProxyComponent::kInvalidBodyIndex;
            const uint32_t index = proxy->AddBox(center, half);
            if (index != ModelCollisionProxyComponent::kInvalidBodyIndex && spline)
                proxy->bodies[static_cast<int>(index)].collision_flags |= SplineCollisionSystem::kSourceCollisionFlag;
            return index;
        }

        float RayDown(const float x, const float y, const float z, const float max_distance = 50.0f) const
        {
            PhysicsRaycastHit hit{};
            if (!physics || !physics->Raycast(math::Vector3f(x, y, z), math::Vector3f(0.0f, 0.0f, -1.0f),
                                              max_distance, hit))
                return -1.0f;
            return hit.distance;
        }

        float RayUp(const float x, const float y, const float z, const float max_distance = 50.0f) const
        {
            PhysicsRaycastHit hit{};
            if (!physics || !physics->Raycast(math::Vector3f(x, y, z), math::Vector3f(0.0f, 0.0f, 1.0f),
                                              max_distance, hit))
                return -1.0f;
            return hit.distance;
        }
    };
}

int main()
{
    logger::InitLogger(OS_TEXT("TestJoltHostScale"));
    GLogInfo(u8"=== sc-jscale: Jolt Spline host scale and shape state ===");

    // Static Spline host: scale applied once to center and half extents; pure pose does not rebuild.
    {
        Fixture f("JoltScaleStatic");
        if (!Check(f.Valid() && f.CreateHost("StaticHost", Mobility::Static, BodyMotionType::Static),
                   "static Spline host created"))
            return 1;
        f.AddBox(math::Vector3f(0.0f, 0.0f, 1.0f), math::Vector3f(0.5f), true);
        Check(f.physics->OnCollisionProxyUpdated(f.entity) == CollisionProxyApplyResult::Applied,
              "static Spline proxy applies");
        const uint32_t body_id = f.rb->jolt_body_id;
        Check(Near(f.RayDown(0.0f, 0.0f, 5.0f), 3.5f),
              "unscaled box includes local center offset");

        f.transform.SetLocalScale(glm::vec3(2.0f));
        f.physics->Update(0.0f);
        const uint32_t scaled_id = f.rb->jolt_body_id;
        Check(f.rb->IsValidBody() && scaled_id != body_id, "scale change rebuilds Spline shape");
        Check(Near(f.RayDown(0.0f, 0.0f, 5.0f), 2.0f),
              "uniform scale applies once to center and extent (top z=3)");

        f.transform.SetLocalPosition(glm::vec3(5.0f, 0.0f, 0.0f));
        f.physics->Update(0.0f);
        Check(f.rb->jolt_body_id == scaled_id, "pure pose change does not rebuild shape");
        Check(Near(f.RayDown(5.0f, 0.0f, 5.0f), 2.0f) && f.RayDown(0.0f, 0.0f, 5.0f) < 0.0f,
              "static pose sync moves existing scaled body");

        // Invalid scale rejects before changing the valid body.
        f.transform.SetLocalScale(glm::vec3(2.0f, 1.0f, 2.0f));
        Check(f.physics->OnCollisionProxyUpdated(f.entity) == CollisionProxyApplyResult::UnsupportedTransform,
              "non-uniform Spline host scale is explicitly rejected");
        Check(f.rb->IsValidBody() && f.rb->jolt_body_id == scaled_id,
              "invalid scale retains previous valid body");
        Check(Near(f.RayDown(5.0f, 0.0f, 5.0f), 2.0f),
              "previous valid scaled shape remains queryable after rejection");

        f.transform.SetLocalScale(glm::vec3(-2.0f, -2.0f, -2.0f));
        Check(f.physics->OnCollisionProxyUpdated(f.entity) == CollisionProxyApplyResult::UnsupportedTransform,
              "negative uniform Spline host scale is rejected");
        f.transform.SetLocalScale(glm::vec3(0.0f));
        Check(f.physics->OnCollisionProxyUpdated(f.entity) == CollisionProxyApplyResult::UnsupportedTransform,
              "zero Spline host scale is rejected");

        f.transform.SetLocalScale(glm::vec3(3.0f));
        f.physics->Update(0.0f);
        Check(f.rb->IsValidBody() && f.rb->jolt_body_id != scaled_id && Near(f.RayDown(5.0f, 0.0f, 8.0f), 3.5f),
              "valid transform recovers rebuild on next boundary");
    }

    // Kinematic host scale rebuilds shape and pre-simulation sync uses scaled body.
    {
        Fixture f("JoltScaleKinematic");
        if (!Check(f.Valid() && f.CreateHost("KinematicHost", Mobility::Movable, BodyMotionType::Kinematic),
                   "kinematic Spline host created"))
            return 1;
        f.AddBox(math::Vector3f(0.0f), math::Vector3f(0.5f), true);
        Check(f.physics->ApplyCollisionProxy(f.entity) == CollisionProxyApplyResult::Applied,
              "kinematic Spline proxy applies");
        const uint32_t body_id = f.rb->jolt_body_id;
        Check(Near(f.RayDown(0.0f, 0.0f, 5.0f), 4.5f), "kinematic unscaled top z=0.5");
        f.transform.SetLocalScale(glm::vec3(3.0f));
        f.physics->Update(1.0f / 60.0f);
        Check(f.rb->jolt_body_id != body_id && Near(f.RayDown(0.0f, 0.0f, 5.0f), 3.5f)
              && f.physics->IsBodyActive(f.rb->jolt_body_id),
              "kinematic scale rebuild is active and top z=1.5");
    }

    // Dynamic host: scale rebuild preserves pose, velocity, mass policy and activation state.
    {
        Fixture f("JoltScaleDynamic");
        if (!Check(f.Valid() && f.CreateHost("DynamicHost", Mobility::Movable, BodyMotionType::Dynamic),
                   "dynamic Spline host created"))
            return 1;
        f.rb->mass = 2.5f;
        f.AddBox(math::Vector3f(0.0f), math::Vector3f(0.5f), true);
        Check(f.physics->ApplyCollisionProxy(f.entity) == CollisionProxyApplyResult::Applied,
              "dynamic Spline proxy applies");
        JPH::BodyInterface *bi = f.physics->GetJoltBodyInterface();
        const uint32_t first_id = f.rb->jolt_body_id;
        const JPH::BodyID first_bid(first_id);
        f.physics->SetPositionAndRotation(first_id, math::Vector3f(3.0f, 4.0f, 5.0f), glm::identity<glm::quat>(), true);
        f.physics->SetLinearVelocity(first_id, math::Vector3f(1.0f, 2.0f, 3.0f));
        f.physics->SetAngularVelocity(first_id, math::Vector3f(0.1f, 0.2f, 0.3f));
        f.rb->Activate();
        Check(f.physics->IsBodyActive(first_id), "dynamic body active before rebuild");

        f.transform.SetLocalScale(glm::vec3(2.0f));
        f.physics->Update(0.0f);
        const uint32_t scaled_id = f.rb->jolt_body_id;
        const JPH::BodyID scaled_bid(scaled_id);
        Check(scaled_id != first_id && bi && bi->IsAdded(scaled_bid),
              "dynamic scale rebuild creates valid replacement body");
        const JPH::RVec3 scaled_pos = bi->GetPosition(scaled_bid);
        const math::Vector3f scaled_vel = f.physics->GetLinearVelocity(scaled_id);
        const math::Vector3f scaled_ang = f.physics->GetAngularVelocity(scaled_id);
        Check(Near(static_cast<float>(scaled_pos.GetX()), 3.0f)
              && Near(static_cast<float>(scaled_pos.GetY()), 4.0f)
              && Near(static_cast<float>(scaled_pos.GetZ()), 5.0f)
              && Near(scaled_vel.x, 1.0f) && Near(scaled_vel.y, 2.0f) && Near(scaled_vel.z, 3.0f)
              && Near(scaled_ang.x, 0.1f) && Near(scaled_ang.y, 0.2f) && Near(scaled_ang.z, 0.3f)
              && f.physics->IsBodyActive(scaled_id),
              "dynamic rebuild preserves pose, linear/angular velocity and active state");
        Check(Near(f.RayDown(3.0f, 4.0f, 8.0f), 2.0f),
              "dynamic scaled shape extent is 1.0 around preserved pose z=5");

        f.physics->DeactivateBody(scaled_id);
        Check(!f.physics->IsBodyActive(scaled_id), "dynamic body deactivated before second rebuild");
        f.transform.SetLocalScale(glm::vec3(3.0f));
        f.physics->Update(0.0f);
        const uint32_t inactive_scaled_id = f.rb->jolt_body_id;
        Check(inactive_scaled_id != scaled_id && !f.physics->IsBodyActive(inactive_scaled_id),
              "dynamic rebuild preserves inactive state");
        const JPH::RVec3 inactive_pos = bi->GetPosition(JPH::BodyID(inactive_scaled_id));
        Check(Near(static_cast<float>(inactive_pos.GetZ()), 5.0f)
              && Near(f.RayDown(3.0f, 4.0f, 10.0f), 3.5f),
              "inactive rebuild preserves body pose and applies scale 3 once");
    }

    // Parent scale rebuilds; parent pure pose change re-syncs without rebuilding.
    {
        Fixture f("JoltScaleParent");
        if (!Check(f.Valid(), "parent fixture initialized"))
            return 1;
        Entity *parent = f.NewEntity("ScaleParent");
        const TransformID parent_id = parent
            ? f.world.Spatial().CreateTransform(parent->GetEntityID(), Mobility::Static) : INVALID_TRANSFORM_ID;
        TransformAccessor parent_tf = f.world.Spatial().GetTransform(parent_id);
        Check(parent && IsValidTransformID(parent_id)
              && f.CreateHost("ChildHost", Mobility::Static, BodyMotionType::Static),
              "parent and child hosts created");
        f.AddBox(math::Vector3f(0.0f, 0.0f, 1.0f), math::Vector3f(0.5f), true);
        f.transform.SetParent(parent_id);
        parent_tf.SetLocalPosition(glm::vec3(4.0f, 0.0f, 0.0f));
        parent_tf.SetLocalScale(glm::vec3(2.0f));
        Check(f.physics->ApplyCollisionProxy(f.entity) == CollisionProxyApplyResult::Applied,
              "child under scaled parent applies");
        const uint32_t parent_scaled_id = f.rb->jolt_body_id;
        Check(Near(f.RayDown(4.0f, 0.0f, 5.0f), 2.0f),
              "parent world scale reaches child shape (top z=3 at parent x=4)");

        parent_tf.SetLocalPosition(glm::vec3(6.0f, 0.0f, 0.0f));
        f.physics->Update(0.0f);
        Check(f.rb->jolt_body_id == parent_scaled_id,
              "parent pure pose change does not rebuild child shape");
        Check(Near(f.RayDown(6.0f, 0.0f, 5.0f), 2.0f) && f.RayDown(4.0f, 0.0f, 5.0f) < 0.0f,
              "parent pose change syncs existing child body");

        parent_tf.SetLocalScale(glm::vec3(4.0f));
        f.physics->Update(0.0f);
        Check(f.rb->jolt_body_id != parent_scaled_id && Near(f.RayDown(6.0f, 0.0f, 9.0f), 3.0f),
              "parent scale change rebuilds child shape with new world scale");
    }

    // Non-Spline proxies keep legacy scale convention; mixed sources scale only Spline bodies.
    {
        Fixture f("JoltScaleMixed");
        if (!Check(f.Valid() && f.CreateHost("MixedHost", Mobility::Static, BodyMotionType::Static),
                   "mixed proxy host created"))
            return 1;
        f.transform.SetLocalScale(glm::vec3(2.0f, 1.0f, 2.0f));
        f.AddBox(math::Vector3f(0.0f, 0.0f, -1.0f), math::Vector3f(0.5f), false);
        Check(f.physics->ApplyCollisionProxy(f.entity) == CollisionProxyApplyResult::Applied,
              "non-Spline proxy is unaffected by non-uniform host scale");
        Check(Near(f.RayUp(0.0f, 0.0f, -5.0f), 3.5f),
              "non-Spline box remains unscaled under host scale");

        f.transform.SetLocalScale(glm::vec3(2.0f));
        f.AddBox(math::Vector3f(0.0f, 0.0f, 1.0f), math::Vector3f(0.5f), true);
        Check(f.physics->OnCollisionProxyUpdated(f.entity) == CollisionProxyApplyResult::Applied,
              "mixed Spline and foreign proxy applies");
        Check(Near(f.RayDown(0.0f, 0.0f, 5.0f), 2.0f),
              "mixed proxy scales Spline box once (top z=3)");
        Check(Near(f.RayUp(0.0f, 0.0f, -5.0f), 3.5f),
              "mixed proxy leaves foreign box unscaled (top z=-1.5)");
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== TestJoltHostScale: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestJoltHostScale: %d checks, %d failed ===", checks, failed);
    return 1;
}
