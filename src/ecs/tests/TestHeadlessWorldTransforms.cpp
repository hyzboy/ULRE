#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/systems/tick/SpatialTransformSystem.h>
#include <hgl/log/Log.h>
#include <cmath>

using namespace hgl;
using namespace hgl::ecs;

int main()
{
    ECSGameplayContext world("HeadlessWorldTransforms");
    world.SetActive(true);

    auto transforms = world.RegisterSystem<SpatialTransformSystem>();
    if (!transforms)
    {
        GLogError(u8"[HeadlessWorldTransforms] SpatialTransformSystem 注册失败");
        return 1;
    }

    Entity *parent = world.CreateEntity("Parent");
    Entity *child = world.CreateEntity("Child");
    if (!parent || !child)
    {
        GLogError(u8"[HeadlessWorldTransforms] 创建实体失败");
        return 2;
    }

    const TransformID parent_id = world.Spatial().CreateTransform(parent->GetEntityID(), Mobility::Movable);
    const TransformID child_id = world.Spatial().CreateTransform(child->GetEntityID(), Mobility::Movable);
    if (!IsValidTransformID(parent_id) || !IsValidTransformID(child_id))
    {
        GLogError(u8"[HeadlessWorldTransforms] 创建变换失败");
        return 3;
    }

    {
        TransformAccessor parent_transform = world.Spatial().GetTransform(parent_id);
        TransformAccessor child_transform = world.Spatial().GetTransform(child_id);
        parent_transform.SetLocalPosition(math::Vector3f(10.0f, 0.0f, 0.0f));
        child_transform.SetLocalPosition(math::Vector3f(0.0f, 5.0f, 0.0f));
        child_transform.SetParent(parent_id);
    }

    world.Tick(1.0f / 60.0f);

    {
        TransformAccessor child_transform = world.Spatial().GetTransform(child_id);
        const math::Vector3f world_pos = child_transform.GetWorldPosition();
        if (std::fabs(world_pos.x - 10.0f) > 1e-4f
            || std::fabs(world_pos.y - 5.0f) > 1e-4f
            || std::fabs(world_pos.z) > 1e-4f)
        {
            GLogError(u8"[HeadlessWorldTransforms] 父子变换求值错误: (%.3f, %.3f, %.3f)",
                      world_pos.x, world_pos.y, world_pos.z);
            return 4;
        }
    }

    const EntityID destroyed_id = child->GetEntityID();
    world.DestroyEntity(destroyed_id);
    if (IsValidTransformID(world.Spatial().GetTransformID(destroyed_id)))
    {
        GLogError(u8"[HeadlessWorldTransforms] 实体销毁后未回收空间变换行");
        return 5;
    }

    world.Shutdown();
    GLogInfo(u8"[HeadlessWorldTransforms] 无物理世界测试通过");
    return 0;
}
