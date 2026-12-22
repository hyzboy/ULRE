#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/support/spatial/ISpatialStateAware.h>

namespace hgl::ecs
{
    ECSGameplayContext::ECSGameplayContext(const AnsiString &name)
        : ECSCoreContext(name)
    {
        spatial_state.Initialize(this, nullptr);
    }

    ECSGameplayContext::~ECSGameplayContext()
    {
        Shutdown();
    }

    void ECSGameplayContext::ConfigureSystem(System *system)
    {
        ECSCoreContext::ConfigureSystem(system);

        if (auto *spatial_consumer = dynamic_cast<ISpatialStateAware *>(system))
        {
            if (!spatial_consumer->GetSpatialState())
                spatial_consumer->SetSpatialState(&spatial_state);
        }
    }

    void ECSGameplayContext::OnEntityDestroying(const EntityID id)
    {
        spatial_state.OnEntityDestroy(id);
    }

    void ECSGameplayContext::Shutdown()
    {
        if (!CanMutateEntities() || IsShutdownInProgress())
            return;

        close_phase = EcsClosePhase::Stopping;
        const bool was_active = active;
        active = false;

        if (was_active)
            system_registry.ShutdownSystems();
        else
            system_registry.ClearRegistrations();

        ClearEntities();
        ClearComponentPools();
        system_registry.ClearElementIndex();
        system_registry.ClearDependencies();
        system_registry.ResetComponentDrivenGroups();
        spatial_state.Clear();

        close_phase = EcsClosePhase::Closed;
    }
}
