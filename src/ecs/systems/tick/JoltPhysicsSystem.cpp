#include <hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/ecs/support/spatial/WorldSpatialState.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/util/hash/FNV1a.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>

#include <Jolt/Jolt.h>
#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Core/TempAllocator.h>
#include <Jolt/Core/JobSystemThreadPool.h>
#include <Jolt/Physics/PhysicsSettings.h>
#include <Jolt/Physics/PhysicsSystem.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyActivationListener.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/Collision/CollideShape.h>

#include <cstdarg>
#include <thread>
#include <unordered_set>
#include <atomic>
#include <algorithm>
#include <cmath>

namespace hgl::ecs
{
    // =========================================================================
    // Jolt 回调与全局生命周期
    // =========================================================================

    static void JoltTraceImpl(const char *inFMT, ...)
    {
        va_list list;
        va_start(list, inFMT);
        char buffer[1024];
        vsnprintf(buffer, sizeof(buffer), inFMT, list);
        va_end(list);
        MLogInfoF(ECSTick,"[Jolt] {}", buffer);
    }

#ifdef JPH_ENABLE_ASSERTS
    static bool JoltAssertFailedImpl(const char *inExpression, const char *inMessage, const char *inFile, JPH::uint inLine)
    {
        MLogErrorF(ECSTick,"[Jolt Assert] {}:{}: ({}) {}", inFile, inLine, inExpression, inMessage ? inMessage : "");
        return true;
    }
#endif

    static std::atomic<int> s_jolt_instance_count{0};

    static void EnsureJoltGlobalInit()
    {
        if (s_jolt_instance_count.fetch_add(1) == 0)
        {
            JPH::RegisterDefaultAllocator();
            JPH::Trace = JoltTraceImpl;
            JPH_IF_ENABLE_ASSERTS(JPH::AssertFailed = JoltAssertFailedImpl;)
            JPH::Factory::sInstance = new JPH::Factory();
            JPH::RegisterTypes();
        }
    }

    static void ReleaseJoltGlobal()
    {
        if (s_jolt_instance_count.fetch_sub(1) == 1)
        {
            JPH::UnregisterTypes();
            delete JPH::Factory::sInstance;
            JPH::Factory::sInstance = nullptr;
        }
    }

    // =========================================================================
    // 物理层定义（ObjectLayer 与 BroadPhaseLayer）
    // =========================================================================

    namespace Layers
    {
        static constexpr JPH::ObjectLayer NON_MOVING = 0;
        static constexpr JPH::ObjectLayer MOVING = 1;
        static constexpr JPH::ObjectLayer SENSOR = 2;
        static constexpr JPH::ObjectLayer NUM_LAYERS = 3;
    }

    namespace BroadPhaseLayers
    {
        static constexpr JPH::BroadPhaseLayer NON_MOVING(0);
        static constexpr JPH::BroadPhaseLayer MOVING(1);
        static constexpr JPH::BroadPhaseLayer SENSOR(2);
        static constexpr JPH::uint NUM_LAYERS(3);
    }

    class BPLayerInterfaceImpl final : public JPH::BroadPhaseLayerInterface
    {
    public:
        BPLayerInterfaceImpl()
        {
            mObjectToBroadPhase[Layers::NON_MOVING] = BroadPhaseLayers::NON_MOVING;
            mObjectToBroadPhase[Layers::MOVING]     = BroadPhaseLayers::MOVING;
            mObjectToBroadPhase[Layers::SENSOR]     = BroadPhaseLayers::SENSOR;
        }

        JPH::uint GetNumBroadPhaseLayers() const override
        {
            return BroadPhaseLayers::NUM_LAYERS;
        }

        JPH::BroadPhaseLayer GetBroadPhaseLayer(JPH::ObjectLayer inLayer) const override
        {
            JPH_ASSERT(inLayer < Layers::NUM_LAYERS);
            return mObjectToBroadPhase[inLayer];
        }

#if defined(JPH_EXTERNAL_PROFILE) || defined(JPH_PROFILE_ENABLED)
        const char *GetBroadPhaseLayerName(JPH::BroadPhaseLayer inLayer) const override
        {
            switch ((JPH::BroadPhaseLayer::Type)inLayer)
            {
            case (JPH::BroadPhaseLayer::Type)BroadPhaseLayers::NON_MOVING: return "NON_MOVING";
            case (JPH::BroadPhaseLayer::Type)BroadPhaseLayers::MOVING:     return "MOVING";
            case (JPH::BroadPhaseLayer::Type)BroadPhaseLayers::SENSOR:     return "SENSOR";
            default: JPH_ASSERT(false); return "INVALID";
            }
        }
#endif

    private:
        JPH::BroadPhaseLayer mObjectToBroadPhase[Layers::NUM_LAYERS];
    };

    class ObjectVsBroadPhaseLayerFilterImpl : public JPH::ObjectVsBroadPhaseLayerFilter
    {
    public:
        bool ShouldCollide(JPH::ObjectLayer inLayer1, JPH::BroadPhaseLayer inLayer2) const override
        {
            switch (inLayer1)
            {
            case Layers::NON_MOVING:
                return inLayer2 == BroadPhaseLayers::MOVING;
            case Layers::MOVING:
                return inLayer2 == BroadPhaseLayers::NON_MOVING || inLayer2 == BroadPhaseLayers::MOVING || inLayer2 == BroadPhaseLayers::SENSOR;
            case Layers::SENSOR:
                return inLayer2 == BroadPhaseLayers::MOVING;
            default:
                return false;
            }
        }
    };

    class ObjectLayerPairFilterImpl : public JPH::ObjectLayerPairFilter
    {
    public:
        bool ShouldCollide(JPH::ObjectLayer inLayer1, JPH::ObjectLayer inLayer2) const override
        {
            switch (inLayer1)
            {
            case Layers::NON_MOVING:
                return inLayer2 == Layers::MOVING;
            case Layers::MOVING:
                return inLayer2 == Layers::NON_MOVING || inLayer2 == Layers::MOVING || inLayer2 == Layers::SENSOR;
            case Layers::SENSOR:
                return inLayer2 == Layers::MOVING;
            default:
                return false;
            }
        }
    };

    // =========================================================================
    // 数学转换辅助
    // =========================================================================

    static inline JPH::Vec3 ToJPH(const math::Vector3f &v) { return JPH::Vec3(v.x, v.y, v.z); }
    static inline math::Vector3f FromJPH(const JPH::Vec3 &v) { return math::Vector3f(v.GetX(), v.GetY(), v.GetZ()); }

    static inline JPH::Quat ToJPH(const glm::quat &q) { return JPH::Quat(q.x, q.y, q.z, q.w); }
    static inline glm::quat FromJPH(const JPH::Quat &q) { return glm::quat(q.GetW(), q.GetX(), q.GetY(), q.GetZ()); }

    static inline uint64_t EntityIDToU64(EntityID id)
    {
        return (static_cast<uint64_t>(id.index) << 16) | static_cast<uint64_t>(id.generation);
    }

    static inline EntityID U64ToEntityID(uint64_t val)
    {
        return EntityID(static_cast<uint32_t>(val >> 16), static_cast<uint16_t>(val & 0xFFFF));
    }

    struct SplineHostTransform
    {
        bool has_transform = false;
        bool valid = true;
        glm::vec3 position = glm::vec3(0.0f);
        glm::quat rotation = glm::identity<glm::quat>();
        glm::vec3 scale = glm::vec3(1.0f);
    };

    static bool NearlyEqual(const float a, const float b)
    {
        return std::fabs(a - b) <= 1e-5f * std::max(1.0f, std::max(std::fabs(a), std::fabs(b)));
    }

    static bool SameVec3(const glm::vec3 &a, const glm::vec3 &b)
    {
        return NearlyEqual(a.x, b.x) && NearlyEqual(a.y, b.y) && NearlyEqual(a.z, b.z);
    }

    static bool SameQuat(const glm::quat &a, const glm::quat &b)
    {
        const float dot = glm::dot(glm::normalize(a), glm::normalize(b));
        return std::fabs(std::fabs(dot) - 1.0f) <= 1e-4f;
    }

    static bool ResolveSplineHostTransform(const WorldSpatialState *spatial,
                                           const EntityID entity_id,
                                           SplineHostTransform &out)
    {
        out = SplineHostTransform{};
        if (!spatial)
            return true;

        const TransformAccessor transform = const_cast<WorldSpatialState *>(spatial)->GetTransformByEntity(entity_id);
        if (!transform.IsValid())
            return true;

        out.has_transform = true;
        const glm::mat4 world = transform.GetWorldMatrix();
        for (int column = 0; column < 4; ++column)
            for (int row = 0; row < 4; ++row)
                if (!std::isfinite(world[column][row]))
                {
                    out.valid = false;
                    return false;
                }

        const glm::vec3 c0(world[0]);
        const glm::vec3 c1(world[1]);
        const glm::vec3 c2(world[2]);
        const float l0 = glm::length(c0);
        const float l1 = glm::length(c1);
        const float l2 = glm::length(c2);
        if (!(l0 > 1e-5f) || !(l1 > 1e-5f) || !(l2 > 1e-5f)
            || !std::isfinite(l0) || !std::isfinite(l1) || !std::isfinite(l2))
        {
            out.valid = false;
            return false;
        }

        const float scale = (l0 + l1 + l2) / 3.0f;
        const float linear_tolerance = 1e-4f * scale;
        const float ortho_tolerance = 1e-4f * l0 * l1;
        const float det = glm::dot(c0, glm::cross(c1, c2));
        if (std::fabs(l0 - l1) > linear_tolerance
            || std::fabs(l0 - l2) > linear_tolerance
            || std::fabs(l1 - l2) > linear_tolerance
            || std::fabs(glm::dot(c0, c1)) > ortho_tolerance
            || std::fabs(glm::dot(c0, c2)) > 1e-4f * l0 * l2
            || std::fabs(glm::dot(c1, c2)) > 1e-4f * l1 * l2
            || det <= 0.0f)
        {
            out.valid = false;
            return false;
        }

        out.position = glm::vec3(world[3]);
        out.rotation = transform.GetWorldRotation();
        out.scale = glm::vec3(scale);
        return true;
    }

    static bool ProxyHasSplineBodies(const ModelCollisionProxyComponent *proxy)
    {
        if (!proxy)
            return false;
        for (uint32_t i = 0; i < proxy->GetBodyCount(); ++i)
        {
            const ModelCollisionBody *body = proxy->GetBody(i);
            if (body && SplineCollisionSystem::IsSplineOwnedBody(*body))
                return true;
        }
        return false;
    }

    static uint64_t ComputeProxyShapeGeneration(const ModelCollisionProxyComponent &proxy)
    {
        hgl::hash::FNV1aHasher64 hash;
        hash << proxy.template_id;
        const uint32_t body_count = proxy.GetBodyCount();
        hash << body_count;
        for (uint32_t i = 0; i < body_count; ++i)
        {
            const ModelCollisionBody *body = proxy.GetBody(i);
            if (!body)
                continue;
            const uint8_t shape = static_cast<uint8_t>(body->shape);
            hash << shape;
            hash << body->local_center.x << body->local_center.y << body->local_center.z;
            hash << body->half_extents.x << body->half_extents.y << body->half_extents.z;
            hash << body->local_rotation.x << body->local_rotation.y << body->local_rotation.z;
            hash << body->radius << body->half_height;
            hash << body->hull_vertex_offset << body->hull_vertex_count;
            hash << body->collision_flags;
            if (body->shape == ModelCollisionShape::ConvexHull)
            {
                const math::Vector3f *verts = proxy.GetHullVertices(i);
                if (verts)
                {
                    for (uint32_t v = 0; v < body->hull_vertex_count; ++v)
                        hash << verts[v].x << verts[v].y << verts[v].z;
                }
            }
        }
        return static_cast<uint64_t>(hash);
    }

    // =========================================================================
    // JoltPhysicsSystem::Impl 内部封装
    // =========================================================================

    struct AppliedCollisionShapeState
    {
        uint64_t shape_generation = 0u;
        glm::vec3 applied_scale = glm::vec3(1.0f);
        glm::vec3 applied_position = glm::vec3(0.0f);
        glm::quat applied_rotation = glm::identity<glm::quat>();
        uint32_t body_id = 0xFFFFFFFFu;
    };

    class JoltPhysicsSystem::Impl
    {
    public:
        std::unique_ptr<JPH::TempAllocatorImpl> temp_allocator;
        std::unique_ptr<JPH::JobSystemThreadPool> job_system;
        BPLayerInterfaceImpl broad_phase_layer_interface;
        ObjectVsBroadPhaseLayerFilterImpl object_vs_broadphase_layer_filter;
        ObjectLayerPairFilterImpl object_layer_pair_filter;
        std::unique_ptr<JPH::PhysicsSystem> physics_system;
        hgl::UnorderedMap<uint64_t, AppliedCollisionShapeState> applied_shapes;

        Impl()
        {
            EnsureJoltGlobalInit();

            // 预留 16MB 物理临时内存
            temp_allocator = std::make_unique<JPH::TempAllocatorImpl>(16 * 1024 * 1024);

            // 多线程工作线程池
            const uint32_t num_threads = std::max(1u, std::thread::hardware_concurrency() - 1);
            job_system = std::make_unique<JPH::JobSystemThreadPool>(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, num_threads);

            physics_system = std::make_unique<JPH::PhysicsSystem>();

            constexpr uint32_t cMaxBodies = 10240;
            constexpr uint32_t cNumBodyMutexes = 0;
            constexpr uint32_t cMaxBodyPairs = 10240;
            constexpr uint32_t cMaxContactConstraints = 10240;

            physics_system->Init(
                cMaxBodies,
                cNumBodyMutexes,
                cMaxBodyPairs,
                cMaxContactConstraints,
                broad_phase_layer_interface,
                object_vs_broadphase_layer_filter,
                object_layer_pair_filter
            );

            // 引擎为 Vulkan 右手系 Z-up，默认重力沿 -Z 轴
            physics_system->SetGravity(JPH::Vec3(0.0f, 0.0f, -9.81f));
        }

        ~Impl()
        {
            applied_shapes.Clear();
            physics_system.reset();
            job_system.reset();
            temp_allocator.reset();
            ReleaseJoltGlobal();
        }
    };

    // =========================================================================
    // JoltPhysicsSystem 外部接口实现
    // =========================================================================

    JoltPhysicsSystem::JoltPhysicsSystem(const std::string &name)
        : System(name)
    {
        SetSchedule(SystemSchedule{kDefaultSystemDomain, kCoreSystemOrderPhysics, SystemGroupKey{}});
    }

    JoltPhysicsSystem::~JoltPhysicsSystem()
    {
        Shutdown();
    }

    void JoltPhysicsSystem::Initialize()
    {
        if (!impl)
        {
            impl = std::make_unique<Impl>();
        }
    }

    void JoltPhysicsSystem::Shutdown()
    {
        impl.reset();
    }

    uint32_t JoltPhysicsSystem::CreateOrUpdateBody(Entity *entity)
    {
        if (!IsCollisionProxyApplySuccess(ApplyCollisionProxy(entity)))
            return 0xFFFFFFFFu;

        auto *rb = GetRigidBody(entity);
        return rb && rb->IsValidBody() ? rb->jolt_body_id : 0xFFFFFFFFu;
    }

    CollisionProxyApplyResult JoltPhysicsSystem::OnCollisionProxyUpdated(Entity *entity)
    {
        return ApplyCollisionProxy(entity);
    }

    CollisionProxyApplyResult JoltPhysicsSystem::ApplyCollisionProxy(Entity *entity)
    {
        if (!entity)
            return CollisionProxyApplyResult::InvalidProxy;
        if (!impl)
            return CollisionProxyApplyResult::NotInitialized;

        auto *proxy = GetModelCollisionProxy(entity);
        auto *rb = GetRigidBody(entity);
        if (!proxy || !proxy->HasCollision())
        {
            if (rb && rb->IsValidBody())
                DestroyBody(rb);
            impl->applied_shapes.DeleteByKey(EntityIDToU64(entity->GetEntityID()));
            return CollisionProxyApplyResult::Removed;
        }

        WorldSpatialState *spatial = GetSpatialState();
        const bool has_spline_bodies = ProxyHasSplineBodies(proxy);
        SplineHostTransform host;
        if (has_spline_bodies)
        {
            ResolveSplineHostTransform(spatial, entity->GetEntityID(), host);
            if (!host.valid)
            {
                MLogWarningF(ECSTick, "[JoltPhysicsSystem] Unsupported host scale for Spline proxy Entity {}; previous body retained",
                             entity->GetEntityID().index);
                return CollisionProxyApplyResult::UnsupportedTransform;
            }
        }
        const glm::vec3 applied_scale = has_spline_bodies ? host.scale : glm::vec3(1.0f);
        const uint64_t shape_generation = ComputeProxyShapeGeneration(*proxy);

        // Build the replacement shape before touching any live body. This keeps
        // the previous valid body intact when shape creation fails.
        JPH::Ref<JPH::StaticCompoundShapeSettings> compound = new JPH::StaticCompoundShapeSettings();
        const uint32_t body_count = proxy->GetBodyCount();
        uint32_t valid_shape_count = 0u;

        for (uint32_t i = 0; i < body_count; ++i)
        {
            const ModelCollisionBody *body = proxy->GetBody(i);
            if (!body)
                continue;

            const bool scale_this = has_spline_bodies && SplineCollisionSystem::IsSplineOwnedBody(*body);
            const float body_scale = scale_this ? applied_scale.x : 1.0f;

            switch (body->shape)
            {
            case ModelCollisionShape::Box:
            {
                JPH::Quat rot = JPH::Quat::sEulerAngles(ToJPH(body->local_rotation));
                compound->AddShape(ToJPH(body->local_center * body_scale), rot,
                    new JPH::BoxShapeSettings(ToJPH(body->half_extents * body_scale)));
                ++valid_shape_count;
                break;
            }
            case ModelCollisionShape::Capsule:
            {
                // ULRE 胶囊体沿局部 Z 轴；Jolt 胶囊体原生沿 Y 轴。
                // 绕 X 轴旋转 +90 度把 Y 轴映射到 +Z 轴
                JPH::Quat align_z = JPH::Quat::sRotation(JPH::Vec3::sAxisX(), 0.5f * JPH::JPH_PI);
                JPH::Quat rot = JPH::Quat::sEulerAngles(ToJPH(body->local_rotation)) * align_z;
                compound->AddShape(ToJPH(body->local_center * body_scale), rot,
                    new JPH::CapsuleShapeSettings(body->half_height * body_scale, body->radius * body_scale));
                ++valid_shape_count;
                break;
            }
            case ModelCollisionShape::ConvexHull:
            {
                const math::Vector3f *verts = proxy->GetHullVertices(i);
                if (verts && body->hull_vertex_count > 0)
                {
                    JPH::Array<JPH::Vec3> points;
                    points.reserve(body->hull_vertex_count);
                    for (uint32_t v = 0; v < body->hull_vertex_count; ++v)
                        points.push_back(ToJPH(verts[v] * body_scale));
                    compound->AddShape(ToJPH(body->local_center * body_scale), JPH::Quat::sIdentity(),
                        new JPH::ConvexHullShapeSettings(points));
                    ++valid_shape_count;
                }
                break;
            }
            case ModelCollisionShape::None:
            default:
                break;
            }
        }

        if (valid_shape_count == 0u)
            return CollisionProxyApplyResult::InvalidProxy;

        JPH::Shape::ShapeResult shapeResult = compound->Create(*impl->temp_allocator);
        if (!shapeResult.IsValid())
        {
            MLogErrorF(ECSTick,"[JoltPhysicsSystem] Failed to create shape for Entity {}: {}",
                      entity->GetEntityID().index, shapeResult.GetError().c_str());
            return CollisionProxyApplyResult::ShapeCreationFailed;
        }

        JPH::Ref<JPH::Shape> shape = shapeResult.Get();

        // Resolve the motion/transform without mutating the component yet.
        RigidBodyComponent defaults;
        const RigidBodyComponent &props = rb ? *rb : defaults;
        BodyMotionType desired_motion = props.motion_type;
        if (!rb && spatial)
        {
            TransformAccessor transform = spatial->GetTransformByEntity(entity->GetEntityID());
            if (transform.IsValid() && transform.IsMovable())
                desired_motion = BodyMotionType::Kinematic;
        }

        glm::vec3 world_pos = host.position;
        glm::quat world_rot = host.rotation;
        if (!host.has_transform && spatial)
        {
            TransformAccessor transform = spatial->GetTransformByEntity(entity->GetEntityID());
            if (transform.IsValid())
            {
                world_pos = transform.GetWorldPosition();
                world_rot = transform.GetWorldRotation();
            }
        }

        JPH::ObjectLayer layer = Layers::NON_MOVING;
        if (props.is_sensor)
            layer = Layers::SENSOR;
        else if (desired_motion != BodyMotionType::Static)
            layer = Layers::MOVING;

        JPH::EMotionType motion_type = JPH::EMotionType::Static;
        if (desired_motion == BodyMotionType::Kinematic)
            motion_type = JPH::EMotionType::Kinematic;
        else if (desired_motion == BodyMotionType::Dynamic)
            motion_type = JPH::EMotionType::Dynamic;

        JPH::BodyInterface &bi = impl->physics_system->GetBodyInterface();
        const bool had_old_body = rb && rb->IsValidBody();
        JPH::BodyID old_body_id;
        bool old_active = false;
        JPH::Vec3 old_linear_velocity = JPH::Vec3::sZero();
        JPH::Vec3 old_angular_velocity = JPH::Vec3::sZero();
        if (had_old_body)
        {
            old_body_id = JPH::BodyID(rb->jolt_body_id);
            old_active = bi.IsActive(old_body_id);
            old_linear_velocity = bi.GetLinearVelocity(old_body_id);
            old_angular_velocity = bi.GetAngularVelocity(old_body_id);
            if (desired_motion == BodyMotionType::Dynamic)
            {
                const JPH::RVec3 old_pos = bi.GetPosition(old_body_id);
                world_pos = glm::vec3(static_cast<float>(old_pos.GetX()),
                                      static_cast<float>(old_pos.GetY()),
                                      static_cast<float>(old_pos.GetZ()));
                world_rot = FromJPH(bi.GetRotation(old_body_id));
            }
        }

        JPH::BodyCreationSettings settings(shape, ToJPH(world_pos), ToJPH(world_rot), motion_type, layer);
        settings.mFriction = props.friction;
        settings.mRestitution = props.restitution;
        settings.mLinearDamping = props.linear_damping;
        settings.mAngularDamping = props.angular_damping;
        settings.mGravityFactor = props.gravity_factor;
        settings.mIsSensor = props.is_sensor;
        settings.mAllowSleeping = props.allow_sleeping;
        settings.mUserData = EntityIDToU64(entity->GetEntityID());
        if (desired_motion == BodyMotionType::Dynamic && props.mass > 0.0f)
        {
            settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
            settings.mMassPropertiesOverride.mMass = props.mass;
        }

        JPH::EActivation activation = had_old_body
            ? (old_active ? JPH::EActivation::Activate : JPH::EActivation::DontActivate)
            : ((desired_motion == BodyMotionType::Static)
                ? JPH::EActivation::DontActivate : JPH::EActivation::Activate);

        JPH::Body *candidate_body = bi.CreateBody(settings);
        if (!candidate_body)
        {
            MLogErrorF(ECSTick,"[JoltPhysicsSystem] Failed to CreateBody for Entity {}", entity->GetEntityID().index);
            return CollisionProxyApplyResult::BodyCreationFailed;
        }
        const JPH::BodyID candidate = candidate_body->GetID();

        bi.AddBody(candidate, activation);
        if (!bi.IsAdded(candidate))
        {
            bi.DestroyBody(candidate);
            return CollisionProxyApplyResult::BodyCreationFailed;
        }

        if (had_old_body && desired_motion != BodyMotionType::Static)
        {
            bi.SetLinearVelocity(candidate, old_linear_velocity);
            bi.SetAngularVelocity(candidate, old_angular_velocity);
        }
        if (had_old_body)
        {
            if (old_active && !bi.IsActive(candidate))
                bi.ActivateBody(candidate);
            else if (!old_active && bi.IsActive(candidate))
                bi.DeactivateBody(candidate);
        }

        RigidBodyComponent *target = rb;
        if (!target)
        {
            target = entity->AddComponent<RigidBodyComponent>();
            if (!target)
            {
                bi.RemoveBody(candidate);
                bi.DestroyBody(candidate);
                return CollisionProxyApplyResult::BodyCreationFailed;
            }
            target->motion_type = desired_motion;
        }

        // Swap only after the candidate is successfully added. DestroyBody checks
        // the old id independently, so the replacement never aliases it.
        if (target->IsValidBody() && target->jolt_body_id != candidate.GetIndexAndSequenceNumber())
            DestroyBody(target);

        target->jolt_body_id = candidate.GetIndexAndSequenceNumber();
        target->physics_system = this;

        AppliedCollisionShapeState state;
        state.shape_generation = shape_generation;
        state.applied_scale = applied_scale;
        state.applied_position = world_pos;
        state.applied_rotation = world_rot;
        state.body_id = target->jolt_body_id;
        impl->applied_shapes[EntityIDToU64(entity->GetEntityID())] = state;
        return CollisionProxyApplyResult::Applied;
    }

    void JoltPhysicsSystem::DestroyBody(Entity *entity)
    {
        if (!entity)
            return;
        auto *rb = GetRigidBody(entity);
        if (rb)
            DestroyBody(rb);
    }

    void JoltPhysicsSystem::DestroyBody(RigidBodyComponent *rb)
    {
        if (!rb || !impl || !rb->IsValidBody())
            return;

        JPH::BodyID body_id(rb->jolt_body_id);
        JPH::BodyInterface &bi = impl->physics_system->GetBodyInterface();

        if (bi.IsAdded(body_id))
        {
            bi.RemoveBody(body_id);
        }
        bi.DestroyBody(body_id);

        rb->jolt_body_id = 0xFFFFFFFFu;
        rb->physics_system = nullptr;
        const EntityID owner = rb->GetOwnerID();
        if (owner.IsValid())
            impl->applied_shapes.DeleteByKey(EntityIDToU64(owner));
    }

    void JoltPhysicsSystem::ActivateBody(uint32_t body_id)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().ActivateBody(JPH::BodyID(body_id));
    }

    void JoltPhysicsSystem::DeactivateBody(uint32_t body_id)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().DeactivateBody(JPH::BodyID(body_id));
    }

    bool JoltPhysicsSystem::IsBodyActive(uint32_t body_id) const
    {
        if (impl && body_id != 0xFFFFFFFFu)
            return impl->physics_system->GetBodyInterface().IsActive(JPH::BodyID(body_id));
        return false;
    }

    void JoltPhysicsSystem::SetLinearVelocity(uint32_t body_id, const math::Vector3f &velocity)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().SetLinearVelocity(JPH::BodyID(body_id), ToJPH(velocity));
    }

    math::Vector3f JoltPhysicsSystem::GetLinearVelocity(uint32_t body_id) const
    {
        if (impl && body_id != 0xFFFFFFFFu)
            return FromJPH(impl->physics_system->GetBodyInterface().GetLinearVelocity(JPH::BodyID(body_id)));
        return math::Vector3f(0.0f);
    }

    void JoltPhysicsSystem::SetAngularVelocity(uint32_t body_id, const math::Vector3f &angular_velocity)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().SetAngularVelocity(JPH::BodyID(body_id), ToJPH(angular_velocity));
    }

    math::Vector3f JoltPhysicsSystem::GetAngularVelocity(uint32_t body_id) const
    {
        if (impl && body_id != 0xFFFFFFFFu)
            return FromJPH(impl->physics_system->GetBodyInterface().GetAngularVelocity(JPH::BodyID(body_id)));
        return math::Vector3f(0.0f);
    }

    void JoltPhysicsSystem::AddForce(uint32_t body_id, const math::Vector3f &force)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().AddForce(JPH::BodyID(body_id), ToJPH(force));
    }

    void JoltPhysicsSystem::AddImpulse(uint32_t body_id, const math::Vector3f &impulse)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().AddImpulse(JPH::BodyID(body_id), ToJPH(impulse));
    }

    void JoltPhysicsSystem::AddTorque(uint32_t body_id, const math::Vector3f &torque)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().AddTorque(JPH::BodyID(body_id), ToJPH(torque));
    }

    void JoltPhysicsSystem::AddAngularImpulse(uint32_t body_id, const math::Vector3f &angular_impulse)
    {
        if (impl && body_id != 0xFFFFFFFFu)
            impl->physics_system->GetBodyInterface().AddAngularImpulse(JPH::BodyID(body_id), ToJPH(angular_impulse));
    }

    void JoltPhysicsSystem::SetPositionAndRotation(uint32_t body_id, const math::Vector3f &pos, const glm::quat &rot, bool activate)
    {
        if (impl && body_id != 0xFFFFFFFFu)
        {
            impl->physics_system->GetBodyInterface().SetPositionAndRotation(
                JPH::BodyID(body_id),
                ToJPH(pos),
                ToJPH(rot),
                activate ? JPH::EActivation::Activate : JPH::EActivation::DontActivate
            );
        }
    }

    void JoltPhysicsSystem::Update(float deltaTime)
    {
        ECSCoreContext *core = GetCoreContext();
        WorldSpatialState *spatial = GetSpatialState();
        if (!core || !impl)
            return;

        uint64_t synced_bodies = 0;
        uint64_t simulated_steps = 0;

        JPH::BodyInterface &bi = impl->physics_system->GetBodyInterface();

        const auto needs_shape_refresh = [this, spatial](Entity *entity,
                                                          ModelCollisionProxyComponent *proxy,
                                                          RigidBodyComponent *rb) -> bool
        {
            if (!impl || !entity || !proxy || !rb || !rb->IsValidBody())
                return false;

            const AppliedCollisionShapeState *state =
                impl->applied_shapes.GetValuePointerByKey(EntityIDToU64(entity->GetEntityID()));
            if (!state || state->body_id != rb->jolt_body_id)
                return true;
            if (state->shape_generation != ComputeProxyShapeGeneration(*proxy))
                return true;
            if (!ProxyHasSplineBodies(proxy))
                return false;

            SplineHostTransform host;
            ResolveSplineHostTransform(spatial, entity->GetEntityID(), host);
            if (!host.valid)
                return true;
            return !SameVec3(host.scale, state->applied_scale);
        };

        // 阶段 1：自动为包含 ModelCollisionProxyComponent 的实体创建或更新刚体
        core->ForEachAliveEntity([this, &needs_shape_refresh](Entity *entity)
        {
            if (!entity)
                return;

            auto *proxy = GetModelCollisionProxy(entity);
            if (!proxy || !proxy->HasCollision())
                return;

            auto *rb = GetRigidBody(entity);
            if (!rb || !rb->IsValidBody())
            {
                CreateOrUpdateBody(entity);
            }
            else if (needs_shape_refresh(entity, proxy, rb))
            {
                ApplyCollisionProxy(entity);
            }
        });

        // 阶段 2：模拟前变换同步（ECS -> Jolt）
        // Kinematic 刚体推送逻辑位移；静态刚体脏变换或父级姿态变化同步
        if (spatial)
        {
            core->ForEachAliveEntity([&bi, deltaTime, spatial, &synced_bodies, this](Entity *entity)
            {
                if (!entity)
                    return;

                auto *rb = GetRigidBody(entity);
                if (!rb || !rb->IsValidBody())
                    return;

                TransformAccessor transform = spatial->GetTransformByEntity(entity->GetEntityID());
                if (!transform.IsValid())
                    return;

                auto *proxy = GetModelCollisionProxy(entity);
                const bool has_spline_bodies = ProxyHasSplineBodies(proxy);
                AppliedCollisionShapeState *state = nullptr;
                if (has_spline_bodies)
                {
                    if (!impl)
                        return;
                    SplineHostTransform host;
                    ResolveSplineHostTransform(spatial, entity->GetEntityID(), host);
                    if (!host.valid)
                        return;
                    state = impl->applied_shapes.GetValuePointerByKey(EntityIDToU64(entity->GetEntityID()));
                    if (!state || state->body_id != rb->jolt_body_id)
                        return;
                    if (!SameVec3(host.scale, state->applied_scale))
                        return;
                }

                JPH::BodyID bid(rb->jolt_body_id);
                const bool transform_was_dirty = transform.IsDirty();
                ++synced_bodies;

                if (rb->motion_type == BodyMotionType::Kinematic)
                {
                    glm::vec3 pos = transform.GetWorldPosition();
                    glm::quat rot = transform.GetWorldRotation();
                    bi.MoveKinematic(bid, ToJPH(pos), ToJPH(rot), deltaTime > 0.0f ? deltaTime : 1.0f / 60.0f);
                    if (state)
                    {
                        state->applied_position = pos;
                        state->applied_rotation = rot;
                    }
                }
                else if (rb->motion_type == BodyMotionType::Static)
                {
                    glm::vec3 pos = transform.GetWorldPosition();
                    glm::quat rot = transform.GetWorldRotation();
                    bool pose_changed = transform_was_dirty;
                    if (!pose_changed && state)
                        pose_changed = !SameVec3(state->applied_position, pos)
                            || !SameQuat(state->applied_rotation, rot);
                    if (pose_changed)
                    {
                        bi.SetPositionAndRotation(bid, ToJPH(pos), ToJPH(rot), JPH::EActivation::DontActivate);
                        if (state)
                        {
                            state->applied_position = pos;
                            state->applied_rotation = rot;
                        }
                    }
                }
            });
        }

        // 阶段 3：执行物理模拟
        if (deltaTime > 0.0f)
        {
            const float clampedDeltaTime = std::min(deltaTime, 0.1f);
            constexpr int collisionSteps = 1;
            impl->physics_system->Update(clampedDeltaTime, collisionSteps, impl->temp_allocator.get(), impl->job_system.get());
            simulated_steps = static_cast<uint64_t>(collisionSteps);
        }

        // 阶段 4：模拟后变换写回（Jolt -> ECS）
        // Dynamic 刚体将解算后的世界位置与姿态写回 TransformAccessor
        if (spatial)
        {
            core->ForEachAliveEntity([&bi, spatial, this](Entity *entity)
            {
                if (!entity)
                    return;

                auto *rb = GetRigidBody(entity);
                if (!rb || !rb->IsValidBody())
                    return;

                if (rb->motion_type == BodyMotionType::Dynamic)
                {
                    JPH::BodyID bid(rb->jolt_body_id);
                    if (bi.IsActive(bid))
                    {
                        JPH::RVec3 jpos = bi.GetPosition(bid);
                        JPH::Quat jrot = bi.GetRotation(bid);

                        TransformAccessor transform = spatial->GetTransformByEntity(entity->GetEntityID());
                        if (transform.IsValid())
                        {
                            transform.SetWorldPosition(FromJPH(jpos));
                            transform.SetWorldRotation(FromJPH(jrot));
                        }
                        if (impl)
                        {
                            AppliedCollisionShapeState *state =
                                impl->applied_shapes.GetValuePointerByKey(EntityIDToU64(entity->GetEntityID()));
                            if (state && state->body_id == rb->jolt_body_id)
                            {
                                state->applied_position = FromJPH(jpos);
                                state->applied_rotation = FromJPH(jrot);
                            }
                        }
                    }
                }
            });
        }
        (void)synced_bodies;
        (void)simulated_steps;
    }

    bool JoltPhysicsSystem::Raycast(const math::Vector3f &origin, const math::Vector3f &direction, float max_distance, PhysicsRaycastHit &out_hit) const
    {
        out_hit = PhysicsRaycastHit();
        if (!impl || max_distance <= 0.0f)
            return false;

        JPH::RRayCast ray(ToJPH(origin), ToJPH(direction * max_distance));
        JPH::RayCastResult result;

        if (impl->physics_system->GetNarrowPhaseQuery().CastRay(ray, result))
        {
            out_hit.has_hit = true;
            out_hit.fraction = result.mFraction;
            out_hit.distance = result.mFraction * max_distance;
            out_hit.position = origin + direction * out_hit.distance;
            out_hit.body_id = result.mBodyID.GetIndexAndSequenceNumber();

            uint64_t user_data = impl->physics_system->GetBodyInterface().GetUserData(result.mBodyID);
            out_hit.entity_id = U64ToEntityID(user_data);
            if (ECSCoreContext *core = GetCoreContext())
                out_hit.entity = core->GetEntity(out_hit.entity_id);

            JPH::BodyLockRead lock(impl->physics_system->GetBodyLockInterface(), result.mBodyID);
            if (lock.Succeeded())
            {
                const JPH::Body &body = lock.GetBody();
                JPH::Vec3 jnormal = body.GetWorldSpaceSurfaceNormal(result.mSubShapeID2, ray.GetPointOnRay(result.mFraction));
                out_hit.normal = FromJPH(jnormal);
            }

            return true;
        }

        return false;
    }

    bool JoltPhysicsSystem::RaycastSegment(const math::Vector3f &start, const math::Vector3f &end, PhysicsRaycastHit &out_hit) const
    {
        const math::Vector3f diff = end - start;
        const float len = glm::length(diff);
        if (len < 1e-6f)
            return false;

        return Raycast(start, diff / len, len, out_hit);
    }

    void JoltPhysicsSystem::OverlapSphere(const math::Vector3f &center, float radius, std::vector<PhysicsOverlapHit> &out_hits) const
    {
        out_hits.clear();
        if (!impl || radius <= 0.0f)
            return;

        JPH::SphereShape sphere_shape(radius);
        JPH::CollideShapeSettings settings;
        JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;

        impl->physics_system->GetNarrowPhaseQuery().CollideShape(
            &sphere_shape,
            JPH::Vec3::sReplicate(1.0f),
            JPH::RMat44::sTranslation(ToJPH(center)),
            settings,
            ToJPH(center),
            collector
        );

        std::unordered_set<uint32_t> seen;
        ECSCoreContext *core = GetCoreContext();
        for (const auto &hit : collector.mHits)
        {
            const uint32_t bid = hit.mBodyID2.GetIndexAndSequenceNumber();
            if (seen.insert(bid).second)
            {
                PhysicsOverlapHit o;
                o.body_id = bid;
                uint64_t user_data = impl->physics_system->GetBodyInterface().GetUserData(hit.mBodyID2);
                o.entity_id = U64ToEntityID(user_data);
                if (core)
                    o.entity = core->GetEntity(o.entity_id);
                out_hits.push_back(o);
            }
        }
    }

    void JoltPhysicsSystem::OverlapBox(const math::Vector3f &center, const math::Vector3f &half_extents, const glm::quat &rotation, std::vector<PhysicsOverlapHit> &out_hits) const
    {
        out_hits.clear();
        if (!impl || half_extents.x <= 0.0f || half_extents.y <= 0.0f || half_extents.z <= 0.0f)
            return;

        JPH::BoxShape box_shape(ToJPH(half_extents));
        JPH::CollideShapeSettings settings;
        JPH::AllHitCollisionCollector<JPH::CollideShapeCollector> collector;

        JPH::RMat44 transform = JPH::RMat44::sRotationTranslation(ToJPH(rotation), ToJPH(center));

        impl->physics_system->GetNarrowPhaseQuery().CollideShape(
            &box_shape,
            JPH::Vec3::sReplicate(1.0f),
            transform,
            settings,
            ToJPH(center),
            collector
        );

        std::unordered_set<uint32_t> seen;
        ECSCoreContext *core = GetCoreContext();
        for (const auto &hit : collector.mHits)
        {
            const uint32_t bid = hit.mBodyID2.GetIndexAndSequenceNumber();
            if (seen.insert(bid).second)
            {
                PhysicsOverlapHit o;
                o.body_id = bid;
                uint64_t user_data = impl->physics_system->GetBodyInterface().GetUserData(hit.mBodyID2);
                o.entity_id = U64ToEntityID(user_data);
                if (core)
                    o.entity = core->GetEntity(o.entity_id);
                out_hits.push_back(o);
            }
        }
    }

    JPH::PhysicsSystem *JoltPhysicsSystem::GetJoltPhysicsSystem()
    {
        return impl ? impl->physics_system.get() : nullptr;
    }

    JPH::BodyInterface *JoltPhysicsSystem::GetJoltBodyInterface()
    {
        return impl ? &impl->physics_system->GetBodyInterface() : nullptr;
    }

    void JoltPhysicsSystem::SetGravity(const math::Vector3f &gravity)
    {
        if (impl)
            impl->physics_system->SetGravity(ToJPH(gravity));
    }

    math::Vector3f JoltPhysicsSystem::GetGravity() const
    {
        if (impl)
            return FromJPH(impl->physics_system->GetGravity());
        return math::Vector3f(0.0f);
    }
}//namespace hgl::ecs
