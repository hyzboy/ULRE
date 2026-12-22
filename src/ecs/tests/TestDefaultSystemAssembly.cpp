#include <hgl/ecs/core/DefaultSystems.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/render/SystemGroupPolicy.h>
#include <hgl/ecs/systems/tick/Transform2DSystem.h>
#include <hgl/ecs/systems/render/collect/LineStatsSystem.h>
#include <hgl/ecs/systems/render/collect/SimpleLineStatsSystem.h>
#include <hgl/ecs/components/Transform2DComponent.h>
#include <hgl/ecs/support/line/SimpleLineRenderPipeline.h>
#include <hgl/ecs/support/line/LineRenderPipeline.h>
#include <hgl/ecs/support/text/TextRenderPipeline.h>
#include <hgl/ecs/support/primitive/PrimitiveRenderPipeline.h>
#include <hgl/common/RenderOptions.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int CountSystems(ECSContext &world)
    {
        int count = 0;
        world.GetSystemRegistry().ForEachRegisteredSystem([&count](System *) { ++count; });
        return count;
    }

    bool IsInstalled(ECSContext &world, SystemGroupID group)
    {
        return world.GetSystemRegistry().IsSystemGroupInstalled(ToSystemGroupKey(group));
    }
}

int main()
{
    ECSContext first("DefaultAssemblyA");
    const DefaultEcsSystems initial = RegisterDefaultEcsSystems(&first, nullptr);
    if (!initial.input_system)
    {
        GLogError(u8"[DefaultAssembly] 默认注册没有返回 InputSystem");
        return 1;
    }

    if (!IsInstalled(first, SystemGroupID::Primitive)
        || !IsInstalled(first, SystemGroupID::Text)
        || !IsInstalled(first, SystemGroupID::Line)
        || IsInstalled(first, SystemGroupID::Hierarchy2D))
    {
        GLogError(u8"[DefaultAssembly] 默认组集合不是 Primitive/Text/Line，或空世界提前安装了 Hierarchy2D");
        return 2;
    }

    if (!first.PipelineRegistry().Get("Primitive")
        || !first.PipelineRegistry().Get("Text")
        || !first.PipelineRegistry().Get("Line")
        || !first.PipelineRegistry().Get("SimpleLine"))
    {
        GLogError(u8"[DefaultAssembly] 默认渲染管线缺失");
        return 3;
    }

    if (first.GetSystem<Transform2DSystem>())
    {
        GLogError(u8"[DefaultAssembly] 空世界提前注册了 2D 层级系统");
        return 4;
    }

#if ULRE_ECS_DEBUG_API
    const bool expect_line_stats = true;
#else
    const bool expect_line_stats = false;
#endif
    if ((first.GetSystem<LineStatsSystem>() != nullptr) != expect_line_stats
        || (first.GetSystem<SimpleLineStatsSystem>() != nullptr) != expect_line_stats)
    {
        GLogError(u8"[DefaultAssembly] 线统计系统装配与调试开关不一致");
        return 5;
    }

    const int systems_before = CountSystems(first);
    const DefaultEcsSystems repeated = RegisterDefaultEcsSystems(&first, nullptr);
    if (!repeated.input_system
        || repeated.input_system != initial.input_system
        || CountSystems(first) != systems_before)
    {
        GLogError(u8"[DefaultAssembly] 重复注册改变了系统实例或数量");
        return 6;
    }

    ECSContext second("DefaultAssemblyB");
    EnsureSystemGroupSystems(&second, SystemGroupID::Hierarchy2D, nullptr);
    if (!IsInstalled(second, SystemGroupID::Hierarchy2D)
        || IsInstalled(first, SystemGroupID::Hierarchy2D))
    {
        GLogError(u8"[DefaultAssembly] 一个世界安装 Hierarchy2D 污染了另一个世界");
        return 7;
    }

    ECSContext triggered("DefaultAssemblyTriggered");
    RegisterDefaultEcsSystems(&triggered, nullptr);
    Entity *entity = triggered.CreateEntity("TwoD");
    if (!entity)
    {
        GLogError(u8"[DefaultAssembly] 无法创建组件触发夹具实体");
        return 8;
    }

    if (IsInstalled(triggered, SystemGroupID::Hierarchy2D)
        || !entity->AddComponent<Transform2DComponent>()
        || !IsInstalled(triggered, SystemGroupID::Hierarchy2D)
        || !triggered.GetSystem<Transform2DSystem>())
    {
        GLogError(u8"[DefaultAssembly] Transform2D 组件未按既有行为懒装 Hierarchy2D");
        return 9;
    }

    first.Shutdown();
    second.Shutdown();
    triggered.Shutdown();
    GLogInfo(u8"[DefaultAssembly] 默认系统装配快照通过");
    return 0;
}
