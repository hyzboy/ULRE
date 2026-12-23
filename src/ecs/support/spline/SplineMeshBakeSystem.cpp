#include <hgl/ecs/support/spline/SplineMeshBakeSystem.h>
#include <hgl/ecs/systems/tick/TransformSystem.h>
#include <hgl/ecs/components/SplineMeshComponent.h>
#include <hgl/ecs/components/InstancedSplineMeshComponent.h>
#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/core/GameplayContext.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/PrimitiveAssetRegistry.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/log/Log.h>
#include <hgl/log/LogModules.h>

namespace hgl::ecs
{
    SplineMeshBakeSystem::SplineMeshBakeSystem(const AnsiString &name)
        : System(name)
    {
        SetExecutionPhase(ExecutionPhase::TickTransform);
        AddDependency<TransformSystem>();
    }

    bool SplineMeshBakeSystem::ResolveSourceBounds(const hgl::PrimitiveHandle &handle,
                                                   const bool use_explicit_bounds,
                                                   const hgl::math::Vector3f &explicit_min,
                                                   const hgl::math::Vector3f &explicit_max,
                                                   hgl::math::Vector3f &out_min,
                                                   hgl::math::Vector3f &out_max) const
    {
        if (use_explicit_bounds)
        {
            out_min = explicit_min;
            out_max = explicit_max;
            return true;
        }

        if (!world_ || !handle.IsValid())
            return false;

        ECSContext *render_world = dynamic_cast<ECSContext *>(world_);
        if (!render_world)
            return false;

        scene::GraphicsContext *graphics = render_world->Environment().GetGraphicsContext();
        scene::PrimitiveAssetRegistry *registry = graphics ? graphics->GetPrimitiveAssetRegistry() : nullptr;
        if (!registry)
            return false;

        scene::PrimitiveAssetRegistry::PrimitiveBorrow borrow = registry->BorrowPrimitive(handle);
        const scene::PrimitiveAsset *asset = borrow.Get();
        if (!asset || !asset->GetGeometry())
            return false;

        const math::AABB &aabb = asset->GetGeometry()->GetBoundingVolumes().aabb;
        out_min = aabb.GetMin();
        out_max = aabb.GetMax();
        return true;
    }

    SplineMeshBakeSystem::State *SplineMeshBakeSystem::EnsureState(
        UnorderedMap<EntityID, SharedPtr<State>> &states, const EntityID entity)
    {
        SharedPtr<State> *existing = states.GetValuePointer(entity);
        if (existing && *existing)
            return *existing;

        SharedPtr<State> state(new State());
        if (!state)
            return nullptr;
        State *raw = state;
        states[entity] = state;
        return raw;
    }

    hgl::SharedPtr<SplineLocalCurveSnapshot> SplineMeshBakeSystem::FindOrBakeLocalCurve(
        const SplineMeshComponent &component,
        SplineMeshStatusReason &out_reason)
    {
        SplineLocalCacheKey key{};
        out_reason = MakeSplineLocalCacheKey(component, key);
        if (out_reason != SplineMeshStatusReason::None)
            return nullptr;

        if (SharedPtr<LocalCacheBucket> *existing = local_caches_.GetValuePointer(key.hash))
        {
            for (SharedPtr<LocalCacheBucket> bucket = *existing; bucket; bucket = bucket->next)
            {
                if (bucket->key == key)
                    return bucket->snapshot;
            }
        }

        SharedPtr<SplineLocalCurveSnapshot> entry(new SplineLocalCurveSnapshot());
        if (!entry)
        {
            out_reason = SplineMeshStatusReason::WaitingResources;
            return nullptr;
        }
        const uint64_t serial = next_local_serial_;
        out_reason = BakeSplineLocalSnapshot(component, serial, *entry.get());
        ++local_bake_count_;
        if (out_reason != SplineMeshStatusReason::None)
        {
            entry->status_reason = out_reason;
            return nullptr;
        }
        ++next_local_serial_;

        SharedPtr<LocalCacheBucket> created(new LocalCacheBucket());
        if (!created)
        {
            out_reason = SplineMeshStatusReason::WaitingResources;
            return nullptr;
        }
        created->key = key;
        created->snapshot = entry;
        if (SharedPtr<LocalCacheBucket> *existing = local_caches_.GetValuePointer(key.hash))
            created->next = *existing;
        local_caches_[key.hash] = created;
        ++local_cache_entry_count_;
        out_reason = SplineMeshStatusReason::None;
        return entry;
    }

    void SplineMeshBakeSystem::UpdateSingleLocal(Entity * /*entity*/,
                                                 SplineMeshComponent *component,
                                                 State &state)
    {
        if (!component)
            return;

        if (!component->enabled)
        {
            state.local_snapshot = nullptr;
            state.local_attempted = true;
            state.local_last_attempt_revision = component->requested_revision;
            state.local_retry_resources = false;
            state.local_last_status = SplineMeshStatusReason::Disabled;
            return;
        }

        const bool need = !state.local_attempted
            || state.local_last_attempt_revision != component->requested_revision
            || state.local_retry_resources
            || state.local_last_status == SplineMeshStatusReason::Disabled;
        if (!need)
            return;

        state.local_attempted = true;
        state.local_last_attempt_revision = component->requested_revision;

        hgl::math::Vector3f source_min{};
        hgl::math::Vector3f source_max{};
        if (!ResolveSourceBounds(component->primitive_handle,
                                 component->use_explicit_source_bounds,
                                 component->source_bounds_min,
                                 component->source_bounds_max,
                                 source_min, source_max))
        {
            state.local_retry_resources = true;
            state.local_last_status = SplineMeshStatusReason::WaitingResources;
            return;
        }

        state.local_retry_resources = false;
        SplineMeshStatusReason reason = SplineMeshStatusReason::None;
        SharedPtr<SplineLocalCurveSnapshot> curve =
            FindOrBakeLocalCurve(*component, reason);
        if (reason != SplineMeshStatusReason::None)
        {
            state.local_last_status = reason;
            if (reason == SplineMeshStatusReason::EmptyCurve || reason == SplineMeshStatusReason::Disabled)
                state.local_snapshot = nullptr;
            return;
        }

        SplineMappingBinding mapping{};
        reason = BuildSplineMappingBinding(*curve, component->bake_mode, component->forward_axis,
                                           component->range_start, component->range_end,
                                           source_min, source_max, mapping);
        if (reason != SplineMeshStatusReason::None)
        {
            state.local_last_status = reason;
            state.local_snapshot = nullptr;
            return;
        }

        SplineInstanceBinding binding{};
        reason = BuildSplineInstanceBinding(curve, mapping, glm::mat4(1.0f), binding);
        if (reason != SplineMeshStatusReason::None)
        {
            state.local_last_status = reason;
            state.local_snapshot = nullptr;
            return;
        }

        SharedPtr<SplineLocalCacheSnapshot> view(new SplineLocalCacheSnapshot());
        if (!view)
        {
            state.local_retry_resources = true;
            state.local_last_status = SplineMeshStatusReason::WaitingResources;
            return;
        }
        view->valid = true;
        view->drawable = true;
        view->status_reason = SplineMeshStatusReason::None;
        view->cpu_revision = component->requested_revision;
        view->serial = next_local_view_serial_++;
        view->section_count = curve->section_count;
        view->instance_count = 1u;
        view->bindings.Add(binding);
        view->has_bounds = mapping.has_bounds;
        view->bounds_min = mapping.bounds_min;
        view->bounds_max = mapping.bounds_max;
        state.local_snapshot = view;
        state.local_last_status = SplineMeshStatusReason::None;
    }

    void SplineMeshBakeSystem::UpdateInstancedLocal(Entity * /*entity*/,
                                                    InstancedSplineMeshComponent *component,
                                                    State &state)
    {
        if (!component)
            return;

        if (!component->enabled)
        {
            state.local_snapshot = nullptr;
            state.local_attempted = true;
            state.local_last_attempt_revision = component->requested_revision;
            state.local_retry_resources = false;
            state.local_last_status = SplineMeshStatusReason::Disabled;
            return;
        }

        const bool need = !state.local_attempted
            || state.local_last_attempt_revision != component->requested_revision
            || state.local_retry_resources
            || state.local_last_status == SplineMeshStatusReason::Disabled;
        if (!need)
            return;

        state.local_attempted = true;
        state.local_last_attempt_revision = component->requested_revision;

        hgl::math::Vector3f source_min{};
        hgl::math::Vector3f source_max{};
        if (!ResolveSourceBounds(component->primitive_handle,
                                 component->use_explicit_source_bounds,
                                 component->source_bounds_min,
                                 component->source_bounds_max,
                                 source_min, source_max))
        {
            state.local_retry_resources = true;
            state.local_last_status = SplineMeshStatusReason::WaitingResources;
            return;
        }

        state.local_retry_resources = false;
        if (component->instances.IsEmpty())
        {
            state.local_snapshot = nullptr;
            state.local_last_status = SplineMeshStatusReason::EmptyCurve;
            return;
        }

        SplineMeshComponent batch_view;
        batch_view.primitive_handle = component->primitive_handle;
        batch_view.source_uri = component->source_uri;
        batch_view.bake_mode = component->bake_mode;
        batch_view.forward_axis = component->forward_axis;
        batch_view.section_count = component->section_count;
        batch_view.frame_options = component->frame_options;
        batch_view.ribbon_up = component->ribbon_up;
        batch_view.bake_options = component->bake_options;
        batch_view.range_start = component->range_start;
        batch_view.range_end = component->range_end;
        batch_view.enabled = true;

        SharedPtr<SplineLocalCacheSnapshot> view(new SplineLocalCacheSnapshot());
        if (!view)
        {
            state.local_retry_resources = true;
            state.local_last_status = SplineMeshStatusReason::WaitingResources;
            return;
        }
        view->valid = true;
        view->drawable = true;
        view->cpu_revision = component->requested_revision;
        view->section_count = component->section_count;
        view->instance_count = component->GetInstanceCount();

        bool bounds_initialized = false;
        hgl::math::Vector3f bounds_min{};
        hgl::math::Vector3f bounds_max{};
        for (int i = 0; i < component->instances.GetCount(); ++i)
        {
            const SplineInstanceItem *item = component->instances[i];
            if (!item)
            {
                state.local_last_status = SplineMeshStatusReason::InvalidCurve;
                state.local_snapshot = nullptr;
                return;
            }
            SplineMeshComponent item_view = batch_view;
            item_view.curve = item->curve;
            SplineMeshStatusReason reason = SplineMeshStatusReason::None;
            SharedPtr<SplineLocalCurveSnapshot> curve =
                FindOrBakeLocalCurve(item_view, reason);
            if (reason != SplineMeshStatusReason::None)
            {
                state.local_last_status = reason;
                if (reason == SplineMeshStatusReason::EmptyCurve || reason == SplineMeshStatusReason::Disabled)
                    state.local_snapshot = nullptr;
                else
                    state.local_snapshot = nullptr;
                return;
            }

            SplineMappingBinding mapping{};
            reason = BuildSplineMappingBinding(*curve, batch_view.bake_mode, batch_view.forward_axis,
                                               batch_view.range_start, batch_view.range_end,
                                               source_min, source_max, mapping);
            if (reason != SplineMeshStatusReason::None)
            {
                state.local_last_status = reason;
                state.local_snapshot = nullptr;
                return;
            }
            SplineInstanceBinding binding{};
            reason = BuildSplineInstanceBinding(curve, mapping, glm::mat4(1.0f), binding);
            if (reason != SplineMeshStatusReason::None)
            {
                state.local_last_status = reason;
                state.local_snapshot = nullptr;
                return;
            }
            view->bindings.Add(binding);
            if (mapping.has_bounds)
            {
                if (!bounds_initialized)
                {
                    bounds_min = mapping.bounds_min;
                    bounds_max = mapping.bounds_max;
                    bounds_initialized = true;
                }
                else
                {
                    if (mapping.bounds_min.x < bounds_min.x) bounds_min.x = mapping.bounds_min.x;
                    if (mapping.bounds_min.y < bounds_min.y) bounds_min.y = mapping.bounds_min.y;
                    if (mapping.bounds_min.z < bounds_min.z) bounds_min.z = mapping.bounds_min.z;
                    if (mapping.bounds_max.x > bounds_max.x) bounds_max.x = mapping.bounds_max.x;
                    if (mapping.bounds_max.y > bounds_max.y) bounds_max.y = mapping.bounds_max.y;
                    if (mapping.bounds_max.z > bounds_max.z) bounds_max.z = mapping.bounds_max.z;
                }
            }
        }

        view->serial = next_local_view_serial_++;
        view->instance_count = static_cast<uint32_t>(view->bindings.GetCount());
        view->has_bounds = bounds_initialized;
        view->bounds_min = bounds_min;
        view->bounds_max = bounds_max;
        view->status_reason = SplineMeshStatusReason::None;
        state.local_snapshot = view;
        state.local_last_status = SplineMeshStatusReason::None;
    }

    void SplineMeshBakeSystem::UpdateSingle(Entity *entity, SplineMeshComponent *component)
    {
        if (!world_ || !entity || !component)
            return;

        const EntityID entity_id = entity->GetEntityID();
        State *state = EnsureState(single_states_, entity_id);
        if (!state)
            return;

        UpdateSingleLocal(entity, component, *state);

        if (!component->enabled)
        {
            component->status_reason = SplineMeshStatusReason::Disabled;
            component->cpu_revision = component->requested_revision;
            state->snapshot = nullptr;
            state->attempted = true;
            state->last_attempt_revision = component->requested_revision;
            state->retry_resources = false;
            return;
        }

        glm::mat4 world_matrix(1.0f);
        uint64_t transform_version = 0u;
        if (ECSContext *render_world = dynamic_cast<ECSContext *>(world_))
        {
            const TransformAccessor transform = render_world->Spatial().GetTransformByEntity(entity_id);
            if (transform.IsValid())
            {
                world_matrix = transform.GetWorldMatrix();
                transform_version = transform.GetVersion();
            }
        }
        else if (ECSGameplayContext *gameplay_world = dynamic_cast<ECSGameplayContext *>(world_))
        {
            const TransformAccessor transform = gameplay_world->Spatial().GetTransformByEntity(entity_id);
            if (transform.IsValid())
            {
                world_matrix = transform.GetWorldMatrix();
                transform_version = transform.GetVersion();
            }
        }

        const bool revision_changed = !state->attempted
            || state->last_attempt_revision != component->requested_revision;
        const bool transform_changed = state->seen_transform_version != transform_version;
        if (!revision_changed && !transform_changed && !state->retry_resources)
            return;

        state->attempted = true;
        state->last_attempt_revision = component->requested_revision;
        state->seen_transform_version = transform_version;
        state->retry_resources = false;

        hgl::math::Vector3f source_min{};
        hgl::math::Vector3f source_max{};
        if (!ResolveSourceBounds(component->primitive_handle,
                                 component->use_explicit_source_bounds,
                                 component->source_bounds_min,
                                 component->source_bounds_max,
                                 source_min, source_max))
        {
            component->status_reason = SplineMeshStatusReason::WaitingResources;
            state->retry_resources = true;
            return;
        }

        SharedPtr<SplineBakedSnapshot> trial(new SplineBakedSnapshot());
        SplineBakedSnapshot *trial_ptr = trial;
        if (!trial_ptr)
            return;
        const SplineMeshStatusReason reason = BakeSplineSnapshot(*component, world_matrix,
                                                                 source_min, source_max,
                                                                 next_serial_, *trial_ptr);
        ++bake_count_;
        if (reason == SplineMeshStatusReason::None)
        {
            ++next_serial_;
            state->snapshot = trial;
            component->cpu_revision = component->requested_revision;
            component->status_reason = SplineMeshStatusReason::None;
            state->retry_resources = false;
            return;
        }

        component->status_reason = reason;
        if (reason == SplineMeshStatusReason::EmptyCurve || reason == SplineMeshStatusReason::Disabled)
        {
            state->snapshot = nullptr;
            component->cpu_revision = component->requested_revision;
            state->retry_resources = false;
        }
    }

    void SplineMeshBakeSystem::UpdateInstanced(Entity *entity, InstancedSplineMeshComponent *component)
    {
        if (!world_ || !entity || !component)
            return;

        const EntityID entity_id = entity->GetEntityID();
        State *state = EnsureState(instanced_states_, entity_id);
        if (!state)
            return;

        UpdateInstancedLocal(entity, component, *state);

        if (!component->enabled)
        {
            component->status_reason = SplineMeshStatusReason::Disabled;
            component->cpu_revision = component->requested_revision;
            state->snapshot = nullptr;
            state->attempted = true;
            state->last_attempt_revision = component->requested_revision;
            state->retry_resources = false;
            return;
        }

        glm::mat4 world_matrix(1.0f);
        uint64_t transform_version = 0u;
        if (ECSContext *render_world = dynamic_cast<ECSContext *>(world_))
        {
            const TransformAccessor transform = render_world->Spatial().GetTransformByEntity(entity_id);
            if (transform.IsValid())
            {
                world_matrix = transform.GetWorldMatrix();
                transform_version = transform.GetVersion();
            }
        }
        else if (ECSGameplayContext *gameplay_world = dynamic_cast<ECSGameplayContext *>(world_))
        {
            const TransformAccessor transform = gameplay_world->Spatial().GetTransformByEntity(entity_id);
            if (transform.IsValid())
            {
                world_matrix = transform.GetWorldMatrix();
                transform_version = transform.GetVersion();
            }
        }

        const bool revision_changed = !state->attempted
            || state->last_attempt_revision != component->requested_revision;
        const bool transform_changed = state->seen_transform_version != transform_version;
        if (!revision_changed && !transform_changed && !state->retry_resources)
            return;

        state->attempted = true;
        state->last_attempt_revision = component->requested_revision;
        state->seen_transform_version = transform_version;
        state->retry_resources = false;

        hgl::math::Vector3f source_min{};
        hgl::math::Vector3f source_max{};
        if (!ResolveSourceBounds(component->primitive_handle,
                                 component->use_explicit_source_bounds,
                                 component->source_bounds_min,
                                 component->source_bounds_max,
                                 source_min, source_max))
        {
            component->status_reason = SplineMeshStatusReason::WaitingResources;
            state->retry_resources = true;
            return;
        }

        SharedPtr<SplineBakedSnapshot> trial(new SplineBakedSnapshot());
        SplineBakedSnapshot *trial_ptr = trial;
        if (!trial_ptr)
            return;
        const SplineMeshStatusReason reason = BakeSplineSnapshot(*component, world_matrix,
                                                                 source_min, source_max,
                                                                 next_serial_, *trial_ptr);
        ++bake_count_;
        if (reason == SplineMeshStatusReason::None)
        {
            ++next_serial_;
            state->snapshot = trial;
            component->cpu_revision = component->requested_revision;
            component->status_reason = SplineMeshStatusReason::None;
            state->retry_resources = false;
            return;
        }

        component->status_reason = reason;
        if (reason == SplineMeshStatusReason::EmptyCurve || reason == SplineMeshStatusReason::Disabled)
        {
            state->snapshot = nullptr;
            component->cpu_revision = component->requested_revision;
            state->retry_resources = false;
        }
    }

    void SplineMeshBakeSystem::Update(float /*deltaTime*/)
    {
        if (!world_)
            return;

        ValueArray<SplineMeshComponent *> single_components;
        world_->GetComponents<SplineMeshComponent>(single_components);
        for (int i = 0; i < single_components.GetCount(); ++i)
        {
            SplineMeshComponent *component = single_components[i];
            if (!component || !component->GetOwner())
                continue;
            if (!world_->GetEntity(component->GetOwnerID()))
                continue;
            UpdateSingle(component->GetOwner(), component);
        }

        ValueArray<InstancedSplineMeshComponent *> instanced_components;
        world_->GetComponents<InstancedSplineMeshComponent>(instanced_components);
        for (int i = 0; i < instanced_components.GetCount(); ++i)
        {
            InstancedSplineMeshComponent *component = instanced_components[i];
            if (!component || !component->GetOwner())
                continue;
            if (!world_->GetEntity(component->GetOwnerID()))
                continue;
            UpdateInstanced(component->GetOwner(), component);
        }

        ReapRemoved();

        // 碰撞代理与烘焙同相位推进；现有物理阶段更早时消费下一物理步。
        collision_.SyncWorld(world_);
    }

    void SplineMeshBakeSystem::Shutdown()
    {
        collision_.Reset();
        for (const auto &pair : single_states_)
            if (pair.second)
                pair.second->local_snapshot = nullptr;
        for (const auto &pair : instanced_states_)
            if (pair.second)
                pair.second->local_snapshot = nullptr;
        local_caches_.Clear();
        local_cache_entry_count_ = 0u;
    }

    void SplineMeshBakeSystem::ReapRemoved()
    {
        ValueArray<EntityID> dead_single;
        for (const auto &pair : single_states_)
        {
            Entity *entity = world_ ? world_->GetEntity(pair.first) : nullptr;
            if (!entity || !entity->HasComponent<SplineMeshComponent>())
                dead_single.Add(pair.first);
        }
        for (int i = 0; i < dead_single.GetCount(); ++i)
            single_states_.DeleteByKey(dead_single[i]);

        ValueArray<EntityID> dead_instanced;
        for (const auto &pair : instanced_states_)
        {
            Entity *entity = world_ ? world_->GetEntity(pair.first) : nullptr;
            if (!entity || !entity->HasComponent<InstancedSplineMeshComponent>())
                dead_instanced.Add(pair.first);
        }
        for (int i = 0; i < dead_instanced.GetCount(); ++i)
            instanced_states_.DeleteByKey(dead_instanced[i]);
    }

    const SplineBakedSnapshot *SplineMeshBakeSystem::GetSnapshot(const EntityID entity) const
    {
        const SharedPtr<State> *state = single_states_.GetValuePointer(entity);
        if (!state || !*state)
            return nullptr;
        const SplineBakedSnapshot *snapshot = (*state)->snapshot;
        return snapshot;
    }

    const SplineBakedSnapshot *SplineMeshBakeSystem::GetInstancedSnapshot(const EntityID entity) const
    {
        const SharedPtr<State> *state = instanced_states_.GetValuePointer(entity);
        if (!state || !*state)
            return nullptr;
        const SplineBakedSnapshot *snapshot = (*state)->snapshot;
        return snapshot;
    }

    const SplineLocalCacheSnapshot *SplineMeshBakeSystem::GetLocalSnapshot(const EntityID entity) const
    {
        const SharedPtr<State> *state = single_states_.GetValuePointer(entity);
        if (!state || !*state)
            return nullptr;
        return (*state)->local_snapshot;
    }

    const SplineLocalCacheSnapshot *SplineMeshBakeSystem::GetInstancedLocalSnapshot(const EntityID entity) const
    {
        const SharedPtr<State> *state = instanced_states_.GetValuePointer(entity);
        if (!state || !*state)
            return nullptr;
        return (*state)->local_snapshot;
    }
}
