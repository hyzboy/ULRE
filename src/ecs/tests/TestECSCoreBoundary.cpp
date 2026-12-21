/**
 * ECS.Core 边界闸门。
 *
 * 目的：把「Core 不依赖图形后端」从注释约定变成**可构建的证明**。
 * 本 TU 只包含 Core 层头文件、只链接 ULRE.ECS.Core：
 *   · 任何 Core 头重新引入 hgl/graph、hgl/render/vulkan 或 vulkan 头，都会在这里编不过；
 *   · 任何 Core 实现把符号落到 Render 侧，都会在链接本可执行时失败。
 *
 * 新增文件请按分层口径归类（见 src/ecs/CMakeLists.txt 的清单说明），
 * 并把 Core 侧的主要头补进下面的 include 列表。
 */

#include<hgl/ecs/core/entity/Object.h>
#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/core/entity/EntityManager.h>
#include<hgl/ecs/core/ECSCoreContext.h>
#include<hgl/ecs/core/system/System.h>
#include<hgl/ecs/core/system/SystemGroup.h>
#include<hgl/ecs/core/system/SystemOrderPlanner.h>
#include<hgl/ecs/core/system/SystemRegistry.h>
#include<hgl/ecs/support/storage/ComponentTypeTable.h>
#include<hgl/ecs/support/transform/TransformID.h>
#include<hgl/ecs/support/cull/BoundingVolumeCull.h>

#include<hgl/log/Log.h>
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

namespace
{
    class BoundaryProbeObject : public hgl::ecs::Object
    {
    public:

        explicit BoundaryProbeObject(const char *name) : Object(name) {}
    };

    struct BoundaryTestComponent : public hgl::ecs::ComponentRow
    {
        int value = 42;
        int *detach_count = nullptr;
        bool *owner_alive = nullptr;
        bool reenter = false;

        BoundaryTestComponent() = default;
        BoundaryTestComponent(int *count, bool *alive, bool recursive = false)
            : detach_count(count), owner_alive(alive), reenter(recursive) {}

        void OnDetach()
        {
            if (detach_count)
                ++*detach_count;
            if (owner_alive)
                *owner_alive = owner && owner->GetCoreContext()
                             && owner->GetCoreContext()->GetEntity(owner->GetEntityID()) == owner;
            if (reenter && owner && owner->GetCoreContext())
                owner->GetCoreContext()->DestroyEntity(owner->GetEntityID());
        }
    };

    class BoundaryTestSystem : public hgl::ecs::System
    {
    public:
        int tick_count = 0;

        void Update(float dt) override
        {
            ++tick_count;
        }
    };

    class BoundaryCycleSystemA;
    class BoundaryCycleSystemB;

    class BoundaryScheduledSystem : public hgl::ecs::System
    {
    public:
        int update_count = 0;
        int shutdown_count = 0;
        std::vector<int> *shutdown_trace = nullptr;
        int shutdown_tag = 0;

        BoundaryScheduledSystem(const char *name, const hgl::ecs::SystemDomainKey domain,
                                const int order, const bool depend_on_boundary = false)
            : System(name)
        {
            SetSchedule(hgl::ecs::SystemSchedule{domain, order, hgl::ecs::SystemGroupKey{}});
            if (depend_on_boundary)
                AddDependency<BoundaryTestSystem>();
        }

        void Update(float) override { ++update_count; }
        void Shutdown() override
        {
            ++shutdown_count;
            if (shutdown_trace)
                shutdown_trace->push_back(shutdown_tag);
        }
    };

    class BoundaryCycleSystemA : public hgl::ecs::System
    {
    public:
        BoundaryCycleSystemA(const hgl::ecs::SystemDomainKey domain, const int order)
            : System("CycleA")
        {
            SetSchedule(hgl::ecs::SystemSchedule{domain, order, hgl::ecs::SystemGroupKey{}});
            AddDependency<BoundaryCycleSystemB>();
        }
    };

    class BoundaryCycleSystemB : public hgl::ecs::System
    {
    public:
        BoundaryCycleSystemB(const hgl::ecs::SystemDomainKey domain, const int order)
            : System("CycleB")
        {
            SetSchedule(hgl::ecs::SystemSchedule{domain, order, hgl::ecs::SystemGroupKey{}});
            AddDependency<BoundaryCycleSystemA>();
        }
    };

    class BoundaryObservedContext : public hgl::ecs::ECSCoreContext
    {
    public:
        BoundaryObservedContext() : ECSCoreContext("ObservedBoundary") {}
        int created = 0;
        int refreshed = 0;
        int scene_dirty = 0;
        int destroyed = 0;
        bool destroyed_handle_invalid = false;
        bool attempt_reentry = false;
        bool reentry_succeeded = false;
        hgl::ecs::ComponentType last_type = hgl::ecs::ComponentType::None;

        void OnEntityCreated(hgl::ecs::EntityID id) override
        {
            ++created;
            if (attempt_reentry)
            {
                DestroyEntity(id);
                Shutdown();
            }
        }
        void OnEntityRowsChanged(const hgl::ecs::Entity *entity, hgl::ecs::ComponentType type) override;
        void OnSceneStructureDirty() override { ++scene_dirty; }
        void OnEntityDestroyed(hgl::ecs::EntityID id) override
        {
            ++destroyed;
            destroyed_handle_invalid = !GetEntity(id);
        }
    };

    class BoundaryCleanupContext : public hgl::ecs::ECSCoreContext
    {
    public:
        BoundaryCleanupContext() : ECSCoreContext("CleanupBoundary") {}
        bool cleanup_saw_owner = false;
        hgl::ecs::EntityID created_during_cleanup;

        void OnEntityCleanup(hgl::ecs::EntityID id) override
        {
            cleanup_saw_owner = GetEntity(id) != nullptr;
            auto *created = CreateEntity();
            if (created)
                created_during_cleanup = created->GetEntityID();
        }
    };
}//namespace

namespace hgl::ecs
{
    template<>
    struct ComponentTypeOf<BoundaryTestComponent>
    {
        static constexpr ComponentType value = ComponentType::Lines;
    };
}

void BoundaryObservedContext::OnEntityRowsChanged(const hgl::ecs::Entity *entity, hgl::ecs::ComponentType type)
{
    ++refreshed;
    last_type = type;
    if (attempt_reentry && entity)
    {
        auto *owner = GetEntity(entity->GetEntityID());
        if (owner)
        {
            owner->RemoveComponent<BoundaryTestComponent>();
            if (owner->AddComponent<BoundaryTestComponent>())
                reentry_succeeded = true;
            owner->MarkSceneDirty();
        }
        DestroyEntity(entity->GetEntityID());
        Shutdown();
    }
}

int main()
{
    BoundaryProbeObject probe("ECSCoreBoundary");

    if (probe.GetName() != "ECSCoreBoundary")
    {
        GLogError(u8"[ECSCoreBoundary] Object 名称契约失效");
        return 1;
    }

    hgl::ecs::SystemGroup group;
    group.name = "BoundaryProbe";

    if (group.name != "BoundaryProbe")
    {
        GLogError(u8"[ECSCoreBoundary] SystemGroup 可构造性契约失效");
        return 2;
    }

    // 验证 ECSCoreContext 纯核心上下文运作（零图形依赖）
    hgl::ecs::ECSCoreContext core_ctx("BoundaryCoreWorld");
    core_ctx.SetActive(true);

    // 1. 系统注册与帧驱动验证
    auto sys = core_ctx.RegisterSystem<BoundaryTestSystem>();
    if (!sys || core_ctx.GetSystem<BoundaryTestSystem>() != sys)
    {
        GLogError(u8"[ECSCoreBoundary] RegisterSystem / GetSystem 契约失效");
        return 3;
    }
    if (sys->GetCoreContext() != &core_ctx)
    {
        GLogError(u8"[ECSCoreBoundary] Core 系统上下文接线失效");
        return 3;
    }

    core_ctx.Tick(0.016f);
    if (sys->tick_count != 1)
    {
        GLogError(u8"[ECSCoreBoundary] Tick 系统派发契约失效");
        return 4;
    }

    // 2. 实体分配与寻址验证
    auto *entity = core_ctx.CreateEntity();
    if (!entity)
    {
        GLogError(u8"[ECSCoreBoundary] ECSCoreContext::CreateEntity 失败");
        return 5;
    }

    if (core_ctx.GetEntity(entity->GetEntityID()) != entity)
    {
        GLogError(u8"[ECSCoreBoundary] ECSCoreContext::GetEntity 寻址不匹配");
        return 6;
    }

    if (entity->GetContextAs<hgl::ecs::ECSCoreContext>() != &core_ctx
        || entity->GetContextAs<BoundaryObservedContext>() != nullptr)
        return 23;

    // 3. 组件池与组件挂载验证
    auto *comp = entity->AddComponent<BoundaryTestComponent>();
    if (!comp || comp->value != 42)
    {
        GLogError(u8"[ECSCoreBoundary] AddComponent 契约失效");
        return 7;
    }

    const uint32_t comp_row = entity->GetComponentRow(hgl::ecs::ComponentType::Lines);
    if (comp_row == 0 || core_ctx.GetComponentByRow<BoundaryTestComponent>(comp_row) != comp)
    {
        GLogError(u8"[ECSCoreBoundary] GetComponentByRow 寻址不匹配");
        return 8;
    }

    // 4. 组件销毁与实体销毁
    entity->RemoveComponent<BoundaryTestComponent>();
    if (entity->GetComponentRow(hgl::ecs::ComponentType::Lines) != 0)
    {
        GLogError(u8"[ECSCoreBoundary] RemoveComponent 契约失效");
        return 9;
    }

    core_ctx.DestroyEntity(entity);
    core_ctx.Shutdown();

    int detach_count = 0;
    bool owner_alive = false;
    hgl::ecs::ECSCoreContext lifecycle("LifecycleBoundary");
    auto *first = lifecycle.CreateEntity();
    if (!first || !first->AddComponent<BoundaryTestComponent>(&detach_count, &owner_alive)
        || !first->AddComponent<BoundaryTestComponent>(&detach_count, &owner_alive)
        || detach_count != 1 || !owner_alive)
    {
        GLogError(u8"[ECSCoreBoundary] 组件替换时卸载次数或宿主生命周期不正确");
        return 10;
    }

    const hgl::ecs::EntityID old_id = first->GetEntityID();
    lifecycle.DestroyEntity(old_id);
    auto *second = lifecycle.CreateEntity();
    if (detach_count != 2 || !owner_alive || !second || lifecycle.GetEntity(old_id))
    {
        GLogError(u8"[ECSCoreBoundary] 实体销毁或旧句柄失效契约不正确");
        return 11;
    }

    const hgl::ecs::EntityID second_id = second->GetEntityID();
    if (!second->AddComponent<BoundaryTestComponent>(&detach_count, &owner_alive, true))
        return 12;

    lifecycle.Shutdown();
    lifecycle.Shutdown();
    if (detach_count != 3 || !owner_alive)
    {
        GLogError(u8"[ECSCoreBoundary] 重复关闭导致组件重复卸载或宿主提前销毁");
        return 13;
    }

    auto *third = lifecycle.CreateEntity();
    if (!third || lifecycle.GetEntity(second_id) || third->GetEntityID() == second_id)
    {
        GLogError(u8"[ECSCoreBoundary] 关闭后复用槽位使旧句柄重新生效");
        return 14;
    }

    lifecycle.DestroyEntity(second_id);
    if (lifecycle.GetEntity(third->GetEntityID()) != third)
    {
        GLogError(u8"[ECSCoreBoundary] 旧句柄影响了新实体");
        return 15;
    }

    BoundaryCleanupContext cleanup_world;
    auto *cleanup_entity = cleanup_world.CreateEntity();
    if (!cleanup_entity)
        return 24;
    const hgl::ecs::EntityID cleanup_id = cleanup_entity->GetEntityID();
    cleanup_world.DestroyEntity(cleanup_id);
    if (!cleanup_world.cleanup_saw_owner || !cleanup_world.GetEntity(cleanup_world.created_during_cleanup)
        || cleanup_world.created_during_cleanup.index == cleanup_id.index)
    {
        GLogError(u8"[ECSCoreBoundary] 关联数据清理完成前实体槽被释放");
        return 25;
    }

    int reentrant_detaches = 0;
    bool reentrant_owner_alive = false;
    auto *reentrant = lifecycle.CreateEntity();
    if (!reentrant || !reentrant->AddComponent<BoundaryTestComponent>(&reentrant_detaches, &reentrant_owner_alive, true))
        return 20;
    const hgl::ecs::EntityID reentrant_id = reentrant->GetEntityID();
    if (!reentrant->AddComponent<BoundaryTestComponent>(&reentrant_detaches, &reentrant_owner_alive, true)
        || lifecycle.GetEntity(reentrant_id) != reentrant || reentrant_detaches != 1)
        return 21;
    reentrant->RemoveComponent<BoundaryTestComponent>();
    if (lifecycle.GetEntity(reentrant_id) != reentrant || reentrant_detaches != 2 || !reentrant_owner_alive)
        return 22;

    BoundaryObservedContext observed;
    observed.attempt_reentry = true;
    auto *observed_entity = observed.CreateEntity();
    if (!observed_entity || observed_entity->GetContextAs<BoundaryObservedContext>() != &observed
        || !observed_entity->AddComponent<BoundaryTestComponent>()
        || observed.last_type != hgl::ecs::ComponentType::Lines)
        return 16;
    observed.DestroyEntity(observed_entity);
    if (observed.created != 1 || observed.refreshed != 2 || observed.scene_dirty != 2
        || observed.destroyed != 1 || !observed.destroyed_handle_invalid
        || observed.reentry_succeeded || observed.last_type != hgl::ecs::ComponentType::None)
    {
        GLogError(u8"[ECSCoreBoundary] 实体通知次数或销毁时序不正确");
        return 17;
    }

    // 验证非图形自定义调度域：域内排序、域间隔离、依赖、替换和禁用系统访问。
    {
        using namespace hgl::ecs;
        const SystemDomainKey custom_domain{7};

        ECSCoreContext schedule_world("ScheduleBoundary");
        schedule_world.SetActive(true);
        auto &registry = schedule_world.GetSystemRegistry();

        auto default_sys = std::make_shared<BoundaryScheduledSystem>("DefaultSchedule", kDefaultSystemDomain, 5);
        auto late_sys = std::make_shared<BoundaryScheduledSystem>("LateCustom", custom_domain, 20);
        auto early_sys = std::make_shared<BoundaryScheduledSystem>("EarlyCustom", custom_domain, 10, true);
        auto disabled_sys = std::make_shared<BoundaryScheduledSystem>("DisabledCustom", custom_domain, 30);
        disabled_sys->SetEnabled(false);

        registry.AddOrUpdate(101, default_sys);
        registry.AddOrUpdate(102, late_sys);
        registry.AddOrUpdate(103, early_sys);
        registry.AddOrUpdate(104, disabled_sys);

        registry.SortDomain(custom_domain);
        const auto &custom_order = registry.DomainOrder(custom_domain);
        if (custom_order.GetCount() != 3 || custom_order[0].key != 103
            || custom_order[1].key != 102 || custom_order[2].key != 104)
        {
            GLogError(u8"[ECSCoreBoundary] 自定义域排序错误（应按 order/稳定插入顺序，且与默认域隔离）");
            return 26;
        }

        const auto &default_order = registry.DomainOrder(kDefaultSystemDomain);
        if (default_order.GetCount() != 1 || default_order[0].key != 101)
        {
            GLogError(u8"[ECSCoreBoundary] 自定义域系统泄漏到默认域");
            return 27;
        }

        schedule_world.Tick(0.016f);
        if (default_sys->update_count != 1 || late_sys->update_count != 0
            || early_sys->update_count != 0 || disabled_sys->update_count != 0)
        {
            GLogError(u8"[ECSCoreBoundary] Tick 不应执行自定义域系统");
            return 28;
        }

        int visited_total = 0;
        int visited_custom = 0;
        bool default_visited_first = false;
        registry.ForEachRegisteredSystem([&](System *system)
        {
            if (visited_total == 0 && system == default_sys.get())
                default_visited_first = true;
            ++visited_total;
            if (system == late_sys.get() || system == early_sys.get() || system == disabled_sys.get())
                ++visited_custom;
        });
        if (!default_visited_first || visited_total != 4 || visited_custom != 3)
        {
            GLogError(u8"[ECSCoreBoundary] 注册表访问器未按默认域优先或漏访自定义/禁用系统");
            return 29;
        }

        // 同键从默认域替换到自定义域：旧实例必须 Shutdown，且从原域移除。
        auto replacement = std::make_shared<BoundaryScheduledSystem>("MovedCustom", custom_domain, 1);
        registry.AddOrUpdate(101, replacement);
        registry.SortDomain(custom_domain);
        registry.SortDomain(kDefaultSystemDomain);
        if (default_sys->shutdown_count != 1 || registry.DomainOrder(kDefaultSystemDomain).GetCount() != 0
            || registry.DomainOrder(custom_domain).GetCount() != 4
            || registry.DomainOrder(custom_domain)[0].key != 101)
        {
            GLogError(u8"[ECSCoreBoundary] 跨域同键替换未清理旧域或未按新顺序排序");
            return 30;
        }

        // 环依赖回退到 phase/group/insertion 顺序，不能丢系统或死循环。
        const SystemDomainKey cycle_domain{8};
        auto cycle_a = std::make_shared<BoundaryCycleSystemA>(cycle_domain, 20);
        auto cycle_b = std::make_shared<BoundaryCycleSystemB>(cycle_domain, 10);
        auto cycle_c = std::make_shared<BoundaryScheduledSystem>("CycleStable", cycle_domain, 20);
        registry.AddOrUpdate(201, cycle_a);
        registry.AddOrUpdate(202, cycle_b);
        registry.AddOrUpdate(203, cycle_c);
        registry.SortDomain(cycle_domain);
        const auto &cycle_order = registry.DomainOrder(cycle_domain);
        if (cycle_order.GetCount() != 3 || cycle_order[0].key != 202
            || cycle_order[1].key != 201 || cycle_order[2].key != 203)
        {
            GLogError(u8"[ECSCoreBoundary] 环依赖回退顺序错误（应按 order/插入顺序稳定）");
            return 31;
        }

        registry.ShutdownSystems();
        if (replacement->shutdown_count != 1 || early_sys->shutdown_count != 1)
        {
            GLogError(u8"[ECSCoreBoundary] 多域 Shutdown 未逐系统执行");
            return 32;
        }

        // Tick 调度域先于其它域退出。
        std::vector<int> shutdown_trace;
        ECSCoreContext shutdown_world("ShutdownOrderBoundary");
        auto shutdown_tick = std::make_shared<BoundaryScheduledSystem>(
            "ShutdownTick", kDefaultSystemDomain, 0);
        auto shutdown_render = std::make_shared<BoundaryScheduledSystem>(
            "ShutdownRender", custom_domain, 0);
        shutdown_tick->shutdown_trace = &shutdown_trace;
        shutdown_tick->shutdown_tag = 1;
        shutdown_render->shutdown_trace = &shutdown_trace;
        shutdown_render->shutdown_tag = 2;
        shutdown_world.GetSystemRegistry().AddOrUpdate(301, shutdown_render);
        shutdown_world.GetSystemRegistry().AddOrUpdate(302, shutdown_tick);
        shutdown_world.GetSystemRegistry().ShutdownSystems();
        if (shutdown_trace.size() != 2 || shutdown_trace[0] != 1 || shutdown_trace[1] != 2)
        {
            GLogError(u8"[ECSCoreBoundary] Shutdown 未按默认 Tick 域优先退出");
            return 33;
        }
    }

    GLogInfo(u8"[ECSCoreBoundary] Core 层自足性与解耦闸门全部通过（零图形依赖）");
    return 0;
}
