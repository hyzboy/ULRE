// PhysicsCollisionExample —— headless Jolt 碰撞验证示例（有限帧自动退出）
// 用法: PhysicsCollisionExample [model.model] [model.collision]
//   无参默认: res/model/Duck.ModelAsset/Duck.model + Duck.collision
//   仅传 model 时只验证简单碰撞表（如 res/model/SimpleCollision.ModelAsset/SimpleCollision.model）
//   · 从 .model MiniPack 读取 SimpleColliderTable(30) 填充 ModelCollisionProxyComponent
//   · 从独立 .collision 读取 CollisionHulls 多凸包填充 ModelCollisionProxyComponent
//   · 创建动态刚体，步进有限帧验证受重力下落
#include "../Shared/AssetProbe.h"

#include <hgl/scene/mesh/CollisionAsset.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/components/ModelCollisionProxyComponent.h>
#include <hgl/ecs/components/RigidBodyComponent.h>
#include <hgl/ecs/systems/tick/JoltPhysicsInstall.h>
#include <hgl/ecs/systems/tick/JoltPhysicsSystem.h>
#include <hgl/log/Logger.h>

#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <cmath>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::scene;
using namespace hgl::scene::collision;
using namespace hgl::scene::modelpack;
using namespace asset_example;

namespace
{
    void QuatToEulerXYZ(const float q[4], float out[3])
    {
        const float w = q[0], x = q[1], y = q[2], z = q[3];
        const float m00 = 1 - 2 * (y * y + z * z);
        const float m10 = 2 * (x * y + z * w);
        const float m02 = 2 * (x * z - y * w);
        const float m21 = 2 * (y * z + x * w);
        const float m22 = 1 - 2 * (x * x + y * y);
        const float sy = -m02;
        out[1] = std::asin(sy > 1.0f ? 1.0f : (sy < -1.0f ? -1.0f : sy));
        if (std::fabs(sy) < 0.999999f)
        {
            out[0] = std::atan2(m21, m22);
            out[2] = std::atan2(m10, m00);
        }
        else
        {
            out[0] = 0.0f;
            out[2] = 0.0f;
        }
    }
}

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OSString(OS_TEXT("PhysicsCollisionExample")));
    const char *modelDefault = "res/model/Duck.ModelAsset/Duck.model";
    const char *collisionDefault = "res/model/Duck.ModelAsset/Duck.collision";
    const char *modelArg = (argc >= 2) ? argv[1] : modelDefault;
    const bool loadComplex = (argc == 1) || (argc >= 3);
    const char *collisionArg = (argc >= 3) ? argv[2] : collisionDefault;

    OSString modelPath;
    if (!ResolveAssetPath(modelArg, modelPath) || !hgl::filesystem::FileExist(modelPath))
    {
        GLogError(u8"model pack not found: %ls", modelPath.c_str());
        GLogError(u8"usage: PhysicsCollisionExample [model.model] [model.collision]");
        return 1;
    }

    ValueArray<PackedSimpleCollider> simple;
    AnsiString err;
    if (!LoadModelSimpleColliders(modelPath, simple, &err))
    {
        GLogError(u8"load simple colliders failed: %s", err.c_str());
        return 1;
    }
    ValueArray<PackedCollisionRef> refs;
    if (!LoadModelCollisionRefs(modelPath, refs, &err))
    {
        GLogError(u8"load collision refs failed: %s", err.c_str());
        return 1;
    }
    CollisionAsset asset;
    OSString collisionPath;
    if (loadComplex)
    {
        ResolveAssetPath(collisionArg, collisionPath);
        if (!LoadCollisionAsset(collisionPath, asset, &err))
        {
            GLogError(u8"load collision asset failed: %s", err.c_str());
            return 1;
        }
    }
    GLogInfo(u8"loaded simple colliders=%d refs=%d collision verts=%d tris=%d hulls=%d mode=%u",
             simple.GetCount(), refs.GetCount(),
             static_cast<int>(asset.vertices.GetCount() / 3),
             static_cast<int>(asset.indices.GetCount() / 3),
             asset.hulls.GetCount(), static_cast<unsigned>(asset.mode));

    ECSContext ctx;
    auto physics = InstallJoltPhysics(&ctx);
    if (!physics)
    {
        GLogError(u8"failed to register JoltPhysicsSystem");
        return 1;
    }

    Entity *entity = ctx.CreateEntity<Entity>("CollisionEntity");
    if (!entity)
        return 1;
    ctx.Spatial().CreateTransform(entity->GetEntityID(), Mobility::Movable);
    TransformAccessor tr = ctx.Spatial().GetTransformByEntity(entity->GetEntityID());
    tr.SetWorldPosition(glm::vec3(0.0f, 0.0f, 5.0f));

    auto *proxy = entity->AddComponent<ModelCollisionProxyComponent>();
    for (int i = 0; i < simple.GetCount(); ++i)
    {
        const PackedSimpleCollider &s = simple[i];
        const glm::vec3 center(s.local_trs.translation[0], s.local_trs.translation[1], s.local_trs.translation[2]);
        const auto shape = static_cast<ModelColliderShape>(s.shape_type);
        if (shape == ModelColliderShape::Box)
        {
            float euler[3] = { 0, 0, 0 };
            QuatToEulerXYZ(s.local_trs.rotation, euler);
            proxy->AddBox(center, glm::vec3(s.params[0], s.params[1], s.params[2]), glm::vec3(euler[0], euler[1], euler[2]));
        }
        else if (shape == ModelColliderShape::Capsule)
        {
            proxy->AddCapsule(center, s.params[0], s.params[1]);
        }
        else if (shape == ModelColliderShape::Sphere)
        {
            proxy->AddCapsule(center, s.params[0], 0.0f);
        }
    }

    ValueArray<glm::vec3> hullVerts;
    for (int h = 0; h < asset.hulls.GetCount(); ++h)
    {
        const CollisionHullRange &r = asset.hulls[h];
        hullVerts.Clear();
        for (uint32_t v = 0; v < r.vertex_count; ++v)
        {
            const uint32_t base = (r.vertex_offset + v) * 3u;
            hullVerts.Add(glm::vec3(asset.vertices[static_cast<int>(base + 0)],
                                    asset.vertices[static_cast<int>(base + 1)],
                                    asset.vertices[static_cast<int>(base + 2)]));
        }
        proxy->AddConvexHull(hullVerts.GetData(), static_cast<uint32_t>(hullVerts.GetCount()),
                             glm::vec3(r.center[0], r.center[1], r.center[2]));
    }

    auto *rb = entity->AddComponent<RigidBodyComponent>();
    rb->motion_type = BodyMotionType::Dynamic;
    rb->mass = 1.0f;
    rb->friction = 0.5f;
    rb->restitution = 0.1f;
    rb->linear_damping = 0.0f;
    rb->angular_damping = 0.0f;
    rb->gravity_factor = 1.0f;

    const uint32_t bid = physics->CreateOrUpdateBody(entity);
    if (bid == 0xFFFFFFFFu || proxy->GetBodyCount() == 0)
    {
        GLogError(u8"failed to create Jolt body (bodies=%u)", proxy->GetBodyCount());
        return 1;
    }

    const float startZ = tr.GetWorldPosition().z;
    for (int step = 0; step < 10; ++step)
        physics->Update(1.0f / 60.0f);
    const float endZ = tr.GetWorldPosition().z;
    GLogInfo(u8"Jolt body created: bodies=%u startZ=%.4f endZ=%.4f", proxy->GetBodyCount(), startZ, endZ);

    if (!(endZ < startZ - 0.001f))
    {
        GLogError(u8"dynamic body did not fall under gravity");
        return 1;
    }
    return 0;
}

