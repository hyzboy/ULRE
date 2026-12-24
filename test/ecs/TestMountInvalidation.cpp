#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/DynamicMeshComponent.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    class RecordingObserver final : public ComponentMountObserver
    {
    public:
        ValueArray<ComponentRow::Identity> events;
        bool accept = true;
        int calls = 0;
        ECSCoreContext *remove_from = nullptr;

        bool OnComponentMountInvalidated(const ComponentRow::Identity &identity) override
        {
            ++calls;
            events.Add(identity);
            if (remove_from)
                remove_from->RemoveComponentMountObserver(this);
            return accept;
        }
    };

    class PoolClearingWorld final : public ECSCoreContext
    {
    public:
        using ECSCoreContext::ECSCoreContext;
        using ECSCoreContext::ClearComponentPools;
    };

    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *message)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"%s", message);
        }
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestMountInvalidation"));
    GLogInfo(u8"=== sc-mount: world-local component invalidation ===");

    // Same entity replacement, removal and immediate re-mount must report only old identities.
    {
        ECSCoreContext world("MountWorld");
        RecordingObserver observer;
        Check(world.AddComponentMountObserver(&observer), "observer registration");
        Check(!world.AddComponentMountObserver(&observer), "duplicate observer rejected");
        Check(!world.AddComponentMountObserver(nullptr), "null observer rejected");
        Check(world.GetComponentMountObserverCount() == 1u, "observer count");

        Entity *entity = world.CreateEntity<Entity>("mount_entity");
        DynamicMeshComponent *first = entity ? entity->AddComponent<DynamicMeshComponent>() : nullptr;
        const ComponentRow::Identity first_id = first ? first->GetIdentity(ComponentType::DynamicMesh)
                                                      : ComponentRow::Identity{};
        Check(first_id.IsValid(), "first mount identity valid");

        entity->RemoveComponent<DynamicMeshComponent>();
        Check(observer.events.GetCount() == 1 && observer.events[0] == first_id,
              "removal reports the old identity");
        Check(!world.IsComponentIdentityCurrent<DynamicMeshComponent>(first_id),
              "old identity is stale after removal");

        DynamicMeshComponent *second = entity->AddComponent<DynamicMeshComponent>();
        const ComponentRow::Identity second_id = second ? second->GetIdentity(ComponentType::DynamicMesh)
                                                        : ComponentRow::Identity{};
        Check(second_id.IsValid() && !(second_id == first_id), "re-mount has a new generation");
        Check(world.IsComponentIdentityCurrent<DynamicMeshComponent>(second_id), "new identity is current");

        DynamicMeshComponent *third = entity->AddComponent<DynamicMeshComponent>();
        const ComponentRow::Identity third_id = third ? third->GetIdentity(ComponentType::DynamicMesh)
                                                      : ComponentRow::Identity{};
        Check(observer.events.GetCount() == 2 && observer.events[1] == second_id,
              "same-type replacement reports the replaced identity");
        Check(third_id.IsValid() && !(third_id == second_id)
              && world.IsComponentIdentityCurrent<DynamicMeshComponent>(third_id),
              "replacement publishes only the new identity");

        entity->DetachAllComponents();
        Check(observer.events.GetCount() == 3 && observer.events[2] == third_id,
              "detach all reports the last row");
        Check(world.GetComponentMountObserverCount() == 1u
              && world.RemoveComponentMountObserver(&observer)
              && !world.RemoveComponentMountObserver(&observer),
              "observer removal succeeds once and is then unregistered");
    }

    // Entity destruction and direct pool clearing both release identities.
    {
        PoolClearingWorld world("ClearWorld");
        RecordingObserver observer;
        world.AddComponentMountObserver(&observer);

        Entity *a = world.CreateEntity<Entity>("a");
        Entity *b = world.CreateEntity<Entity>("b");
        DynamicMeshComponent *ca = a->AddComponent<DynamicMeshComponent>();
        DynamicMeshComponent *cb = b->AddComponent<DynamicMeshComponent>();
        const ComponentRow::Identity ia = ca->GetIdentity(ComponentType::DynamicMesh);
        const ComponentRow::Identity ib = cb->GetIdentity(ComponentType::DynamicMesh);

        world.DestroyEntity(a);
        Check(observer.events.GetCount() == 1 && observer.events[0] == ia,
              "entity destruction reports its component identity");

        world.ClearComponentPools();
        Check(observer.events.GetCount() == 2 && observer.events[1] == ib,
              "clearing active pools reports each remaining identity");
        Check(!world.IsComponentIdentityCurrent<DynamicMeshComponent>(ib),
              "cleared pool identity is stale");
    }

    // The same numeric entity id in two worlds is scoped by the receiving world.
    {
        ECSCoreContext world_a("A");
        ECSCoreContext world_b("B");
        RecordingObserver observer_a;
        RecordingObserver observer_b;
        world_a.AddComponentMountObserver(&observer_a);
        world_b.AddComponentMountObserver(&observer_b);

        Entity *a = world_a.CreateEntity<Entity>("a");
        Entity *b = world_b.CreateEntity<Entity>("b");
        Check(a->GetEntityID() == b->GetEntityID(), "fresh worlds reuse the same numeric entity id");
        DynamicMeshComponent *ca = a->AddComponent<DynamicMeshComponent>();
        b->AddComponent<DynamicMeshComponent>();
        const ComponentRow::Identity ia = ca->GetIdentity(ComponentType::DynamicMesh);

        a->RemoveComponent<DynamicMeshComponent>();
        Check(observer_a.events.GetCount() == 1 && observer_a.events[0] == ia,
              "world A reports its own mount");
        Check(observer_b.events.GetCount() == 0,
              "world B is not notified for an equal id in another world");
    }

    // A failing receiver must not block later receivers or disappear silently.
    {
        ECSCoreContext world("ObserverFaultWorld");
        RecordingObserver failing;
        failing.accept = false;
        RecordingObserver healthy;
        world.AddComponentMountObserver(&failing);
        world.AddComponentMountObserver(&healthy);

        Entity *entity = world.CreateEntity<Entity>("entity");
        DynamicMeshComponent *component = entity->AddComponent<DynamicMeshComponent>();
        const ComponentRow::Identity id = component->GetIdentity(ComponentType::DynamicMesh);
        entity->RemoveComponent<DynamicMeshComponent>();

        Check(failing.calls == 1 && healthy.calls == 1 && healthy.events[0] == id,
              "a failed receiver does not block delivery to the next observer");
        Check(world.GetComponentMountObserverCount() == 2u,
              "a failed receiver stays registered for the owner to retry/cleanup");
    }

    // Self-removal during dispatch must not invalidate the iteration snapshot.
    {
        ECSCoreContext world("ObserverSelfRemoveWorld");
        RecordingObserver self_removing;
        self_removing.remove_from = &world;
        RecordingObserver later;
        world.AddComponentMountObserver(&self_removing);
        world.AddComponentMountObserver(&later);

        Entity *entity = world.CreateEntity<Entity>("entity");
        entity->AddComponent<DynamicMeshComponent>();
        entity->RemoveComponent<DynamicMeshComponent>();

        Check(self_removing.calls == 1 && later.calls == 1,
              "self-removing observer still lets later observers receive the event");
        Check(world.GetComponentMountObserverCount() == 1u, "self-removed observer is unregistered");
        Check(!world.RemoveComponentMountObserver(&self_removing), "self-removal took effect");
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== TestMountInvalidation: %d checks passed ===", checks);
    }
    else
    {
        GLogError(u8"=== TestMountInvalidation: %d checks, %d failed ===", checks, failed);
    }
    return failed == 0 ? 0 : 1;
}
