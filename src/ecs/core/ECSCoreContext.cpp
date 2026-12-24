#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/ecs/support/storage/FrameProfiler.h>
#include <hgl/time/Time.h>
#include <typeinfo>

namespace hgl::ecs
{
    ECSCoreContext::ECSCoreContext(const char *name)
        : Object(name), system_registry(this)
    {
        entity_manager = new EntityManager();
    }

    ECSCoreContext::ECSCoreContext(const AnsiString &name)
        : Object(name), system_registry(this)
    {
        entity_manager = new EntityManager();
    }

    ECSCoreContext::~ECSCoreContext()
    {
        Shutdown();
    }

    void ECSCoreContext::Shutdown()
    {
        if (!CanMutateEntities() || IsShutdownInProgress())
            return;
        close_phase = EcsClosePhase::Stopping;
        active = false;

        ClearEntities();
        ClearComponentPools();

        close_phase = EcsClosePhase::Closed;
    }

    void ECSCoreContext::ClearComponentPools()
    {
        ValueArray<ComponentRow::Identity> identities;
        for (uint32_t i = 1; i < COMPONENT_TYPE_COUNT; ++i)
        {
            const ComponentType type = static_cast<ComponentType>(i);
            ComponentPoolBase *pool = component_pool_registry.Get(type);
            if (!pool)
                continue;
            for (uint32_t row = 0; row < pool->GetActiveCount(); ++row)
            {
                const ComponentRow::Identity identity = pool->GetActiveIdentity(row);
                if (identity.IsValid())
                    identities.Add(identity);
            }
        }

        component_pool_registry.Clear();

        for (int i = 0; i < identities.GetCount(); ++i)
            NotifyComponentMountInvalidated(identities[i]);
    }

    bool ECSCoreContext::AddComponentMountObserver(ComponentMountObserver *observer)
    {
        if (!observer || component_mount_observers_.FindPositionByValue(observer) >= 0)
            return false;
        component_mount_observers_.Add(observer);
        return true;
    }

    bool ECSCoreContext::RemoveComponentMountObserver(ComponentMountObserver *observer)
    {
        const int index = component_mount_observers_.FindPositionByValue(observer);
        if (index < 0)
            return false;
        component_mount_observers_[index] = nullptr;
        return true;
    }

    uint32_t ECSCoreContext::GetComponentMountObserverCount() const
    {
        uint32_t count = 0;
        for (int i = 0; i < component_mount_observers_.GetCount(); ++i)
            if (component_mount_observers_[i])
                ++count;
        return count;
    }

    void ECSCoreContext::NotifyComponentMountInvalidated(const ComponentRow::Identity &identity)
    {
        if (!identity.IsValid())
            return;

        ValueArray<ComponentMountObserver *> snapshot;
        snapshot.Reserve(component_mount_observers_.GetCount());
        for (int i = 0; i < component_mount_observers_.GetCount(); ++i)
            if (ComponentMountObserver *observer = component_mount_observers_[i])
                snapshot.Add(observer);

        for (int i = 0; i < snapshot.GetCount(); ++i)
            snapshot[i]->OnComponentMountInvalidated(identity);
    }

    Entity *ECSCoreContext::GetEntity(EntityID id)
    {
        return entity_manager ? entity_manager->GetEntity(id) : nullptr;
    }

    const Entity *ECSCoreContext::GetEntity(EntityID id) const
    {
        const EntityManager *em = entity_manager;
        return em ? em->GetEntity(id) : nullptr;
    }

    void ECSCoreContext::DestroyEntity(EntityID id)
    {
        if (!CanMutateEntities())
            return;
        Entity *entity = GetEntity(id);
        if (!entity || entity->destroying)
            return;

        entity->destroying = true;
        OnEntityDestroying(id);
        entity->DetachAllComponents();
        OnEntityCleanup(id);
        entity_manager->DestroyEntity(id);
        NotifyEntityDestroyed(id);
    }

    bool ECSCoreContext::CanMutateEntities()
    {
        if (!notifying_entity_lifecycle && !mutating_component)
            return true;

        LogErrorF("实体生命周期或组件生命周期回调期间不能修改实体或组件生命周期");
        return false;
    }

    void ECSCoreContext::ClearEntities()
    {
        ValueArray<EntityID> ids;
        ForEachAliveEntity([&ids](const Entity *entity)
        {
            ids.Add(entity->GetEntityID());
        });

        for (int i = 0; i < ids.GetCount(); ++i)
            DestroyEntity(ids[i]);
    }

    void ECSCoreContext::DestroyEntity(Entity *entity)
    {
        if (entity)
            DestroyEntity(entity->GetEntityID());
    }

    void ECSCoreContext::DestroyComponent(const ComponentType type, const uint32_t row)
    {
        if (row == 0 || !IsValidComponentType(type))
            return;

        ComponentPoolBase *pool = component_pool_registry.Get(type);
        if (!pool)
            return;

        const ComponentRow *header = pool->GetRowHeader(row);
        const ComponentRow::Identity identity = header ? header->GetIdentity(type) : ComponentRow::Identity{};

        MutationScope scope(mutating_component);
        pool->DestroyRow(row);
        OnComponentRowRemoved(type);
        if (identity.IsValid())
            NotifyComponentMountInvalidated(identity);
    }

    void ECSCoreContext::SetSystemGroupEnabled(SystemGroupKey group, bool enabled)
    {
        system_registry.SetGroupEnabled(group, enabled);
    }

    void ECSCoreContext::RunSystemUpdate(System *system, float deltaTime)
    {
        if (!system)
            return;
        if (!system->IsEnabled())
            return;

        if (FrameProfiler::IsEnabled())
        {
            const uint64_t t0 = GetUptimeUs();
            system->Update(deltaTime);
            AnsiString name = system->GetName();
            if (name.IsEmpty())
                name = AnsiString(typeid(*system).name());
            SystemProfiler::Add(name, system->GetRenderElementType(),
                                static_cast<uint32_t>(system->GetSchedule().order),
                                GetUptimeUs() - t0);
        }
        else
        {
            system->Update(deltaTime);
        }
    }

    void ECSCoreContext::Tick(float deltaTime)
    {
        if (!active)
            return;

        system_registry.SortDomain(kDefaultSystemDomain);

        for (auto &entry : system_registry.DomainOrder(kDefaultSystemDomain))
        {
            if (entry.system)
                RunSystemUpdate(entry.system.get(), deltaTime);
        }
    }
}
