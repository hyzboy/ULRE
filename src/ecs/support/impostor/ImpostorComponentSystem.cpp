#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/support/impostor/ImpostorComponentSystem.h>
#include<hgl/ecs/components/ImpostorComponent.h>
#include<hgl/ecs/components/ModelRefComponent.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/scene/impostor/ImpostorDemand.h>
#include<hgl/scene/impostor/ImpostorDemandCoordinator.h>
#include<hgl/scene/impostor/ImpostorSourceInput.h>
#include<hgl/scene/impostor/ImpostorViews.h>
#include<hgl/type/ValueArray.h>
#include<cmath>

namespace hgl::ecs
{
    ImpostorComponentSystem::ImpostorComponentSystem()
        : producer_domain_(scene::impostor::AllocateImpostorDemandProducerDomain())
    {
    }

    ImpostorComponentSystem::ImpostorComponentSystem(ECSContext *world, scene::GraphicsContext *graphics,
                                                      InstanceRenderPipeline *pipeline)
        : producer_domain_(scene::impostor::AllocateImpostorDemandProducerDomain())
    {
        Initialize(world, graphics, pipeline);
    }

    ImpostorComponentSystem::~ImpostorComponentSystem()
    {
        Clear();
    }

    void ImpostorComponentSystem::Initialize(ECSContext *world, scene::GraphicsContext *graphics,
                                              InstanceRenderPipeline *pipeline)
    {
        if (world_ == world && graphics_ == graphics && pipeline_ == pipeline)
            return;
        if (!bindings_.IsEmpty() || !groups_.IsEmpty())
            Clear();
        else if (lod_system_)
            lod_system_->Clear();
        world_ = world;
        graphics_ = graphics;
        pipeline_ = pipeline;
        lod_system_ = world ? new ImpostorLodSystem(world) : nullptr;
    }

    ImpostorComponent *ImpostorComponentSystem::ResolveComponent(const ComponentRow::Identity &identity) const
    {
        if (!world_ || !world_->IsComponentIdentityCurrent<ImpostorComponent>(identity))
            return nullptr;
        const Entity *entity = world_->GetEntity(identity.entity);
        if (!entity)
            return nullptr;
        ImpostorComponent *component = world_->GetComponentByRow<ImpostorComponent>(
            entity->GetComponentRow(ComponentType::Impostor));
        if (!component || component->GetIdentity(ComponentType::Impostor) != identity)
            return nullptr;
        return component;
    }

    namespace
    {
        float NormalizeMissingAngle(const float angle)
        {
            if (!std::isfinite(angle) || angle < 0.0f)
                return 0.0f;
            return angle > 180.0f ? 180.0f : angle;
        }
    }

    bool ImpostorComponentSystem::ResolveSourceKey(const ImpostorComponent &component,
                                                   SourceKey &out,
                                                   scene::impostor::ImpostorStatusReason &out_reason) const
    {
        out = SourceKey{};
        out_reason = scene::impostor::ImpostorStatusReason::None;
        if (component.source_kind == ImpostorSourceKind::Baked)
        {
            out.kind = ImpostorSourceKind::Baked;
            out.uri = component.asset_uri;
            if (out.uri.IsEmpty())
            {
                out_reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                return false;
            }
            return true;
        }

        out.kind = ImpostorSourceKind::Generated;
        scene::impostor::ImpostorGenerateSpec spec = component.generate_spec;
        AnsiString model_uri = component.model_uri;
        if (model_uri.IsEmpty())
            model_uri = spec.model_uri;
        if (model_uri.IsEmpty() && component.generate_model_entity.IsValid() && world_)
        {
            const Entity *entity = world_->GetEntity(component.generate_model_entity);
            if (entity)
                if (const ModelRefComponent *model_ref = entity->GetComponent<ModelRefComponent>())
                    model_uri = model_ref->uri;
        }
        if (model_uri.IsEmpty())
        {
            out_reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
            return false;
        }
        if (!scene::impostor::ValidateImpostorGenerateSpecInput(spec))
        {
            out_reason = scene::impostor::ImpostorStatusReason::InvalidSpec;
            return false;
        }
        scene::impostor::ImpostorViewLayout layout;
        if (!scene::impostor::BuildImpostorViewLayout(spec.views, layout)
         || layout.views.GetCount() <= 0)
        {
            out_reason = scene::impostor::ImpostorStatusReason::InvalidSpec;
            return false;
        }
        if (spec.model_uri.IsEmpty())
            spec.model_uri = model_uri;
        out.full_bake = spec.strategy == scene::impostor::ImpostorGenerationStrategy::Full;
        spec.strategy = scene::impostor::ImpostorGenerationStrategy::OnDemand;

        out.generate = scene::impostor::ImpostorJobRequest();
        out.generate.spec = spec;
        out.generate.model_uri = model_uri;
        out.generate.views_per_step = component.generate_views_per_step > 0u
            ? component.generate_views_per_step : 1u;
        out.generate.max_bytes = 128ull * 1024ull * 1024ull;
        out.layer_count = static_cast<uint32_t>(layout.views.GetCount());
        out.generate_index_key = scene::impostor::ImpostorJobManager::ComputeRequestSourceIndexKey(out.generate);
        return true;
    }

    ImpostorComponentSystem::AssetGroup *ImpostorComponentSystem::FindAssetGroup(const SourceKey &source) const
    {
        for (int i = 0; i < groups_.GetCount(); ++i)
            if (groups_[i] && groups_[i]->key.Matches(source))
                return groups_[i];
        return nullptr;
    }

    ImpostorComponentSystem::AssetGroup *ImpostorComponentSystem::EnsureAssetGroup(const SourceKey &source)
    {
        if (AssetGroup *existing = FindAssetGroup(source))
            return existing;
        AssetGroup *group = groups_.Create();
        if (group)
        {
            group->group_id = next_group_id_++;
            group->key = source;
        }
        return group;
    }

    bool ImpostorComponentSystem::EnsureGeneratedSubscription(AssetGroup &group)
    {
        if (group.key.kind != ImpostorSourceKind::Generated)
            return true;
        if (group.demand_ticket != 0u)
            return true;
        if (group.demand_failed)
            return false;
        if (!graphics_ || producer_domain_ == 0u)
            return false;
        scene::impostor::ImpostorDemandCoordinator *coord = graphics_->PeekImpostorDemandCoordinator();
        if (!coord)
            coord = graphics_->GetImpostorDemandCoordinator();
        if (!coord)
            return false;
        const uint64_t ticket = scene::impostor::AllocateImpostorDemandSubscriptionTicket();
        if (ticket == 0u)
            return false;
        scene::impostor::ImpostorSharedSourceRequest request;
        request.kind = scene::impostor::ImpostorSharedSourceKind::AutoGenerate;
        request.generate = group.key.generate;
        scene::impostor::ImpostorSharedSourceReason why =
            scene::impostor::ImpostorSharedSourceReason::None;
        const uint64_t shared = coord->Subscribe(producer_domain_, ticket, request,
                                                 group.key.layer_count, &why);
        if (shared == 0u)
        {
            if (why == scene::impostor::ImpostorSharedSourceReason::InvalidGenerateRequest)
            {
                group.demand_failed = true;
                group.demand_failure_reason = scene::impostor::ImpostorStatusReason::InvalidSpec;
            }
            return false;
        }
        group.demand_ticket = ticket;
        group.demand_shared_id = shared;
        return true;
    }

    void ImpostorComponentSystem::ReleaseGeneratedSubscription(AssetGroup &group)
    {
        if (group.demand_ticket != 0u && graphics_ && producer_domain_ != 0u)
        {
            if (scene::impostor::ImpostorDemandCoordinator *coord =
                    graphics_->PeekImpostorDemandCoordinator())
                coord->Unsubscribe(producer_domain_, group.demand_ticket);
        }
        group.demand_ticket = 0u;
        group.demand_shared_id = 0u;
    }

    scene::impostor::ImpostorAssetLoadState ImpostorComponentSystem::GetAssetState(
        const AssetGroup &group, scene::impostor::ImpostorStatusReason &out_reason) const
    {
        if (group.key.kind == ImpostorSourceKind::Baked)
        {
            if (!group.loader)
            {
                out_reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                return scene::impostor::ImpostorAssetLoadState::Idle;
            }
            out_reason = group.loader->GetReason();
            return group.loader->GetState();
        }
        if (group.demand_failed && (!group.snapshot || !group.snapshot->IsValid()))
        {
            out_reason = group.demand_failure_reason != scene::impostor::ImpostorStatusReason::None
                ? group.demand_failure_reason
                : scene::impostor::ImpostorStatusReason::ResourceNotReady;
            return scene::impostor::ImpostorAssetLoadState::Failed;
        }
        if (group.snapshot && group.snapshot->IsValid())
        {
            out_reason = scene::impostor::ImpostorStatusReason::None;
            return scene::impostor::ImpostorAssetLoadState::Ready;
        }
        out_reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
        return scene::impostor::ImpostorAssetLoadState::Loading;
    }

    ImpostorComponentSystem::BatchGroup *ImpostorComponentSystem::FindBatchGroup(
        const AssetGroup *asset,
        const SharedPtr<scene::impostor::ImpostorSnapshot> &snapshot,
        const scene::impostor::ImpostorMissingViewPolicy policy,
        const float max_angle_deg) const
    {
        for (int i = 0; i < batch_groups_.GetCount(); ++i)
        {
            BatchGroup *group = batch_groups_[i];
            if (group && group->asset == asset
             && group->snapshot.get() == snapshot.get()
             && group->missing_policy == policy
             && group->missing_max_angle_deg == max_angle_deg)
                return group;
        }
        return nullptr;
    }

    ImpostorComponentSystem::BatchGroup *ImpostorComponentSystem::EnsureBatchGroup(
        AssetGroup *asset,
        const SharedPtr<scene::impostor::ImpostorSnapshot> &snapshot,
        const scene::impostor::ImpostorMissingViewPolicy policy,
        const float max_angle_deg)
    {
        if (BatchGroup *existing = FindBatchGroup(asset, snapshot, policy, max_angle_deg))
            return existing;
        BatchGroup *group = batch_groups_.Create();
        if (!group)
            return nullptr;
        group->group_id = next_group_id_++;
        group->asset = asset;
        group->snapshot = snapshot;
        group->missing_policy = policy;
        group->missing_max_angle_deg = max_angle_deg;
        return group;
    }

    void ImpostorComponentSystem::DisableBinding(Binding &binding)
    {
        if (binding.batch_group && binding.instance != UINT32_MAX)
        {
            BatchGroup *group = binding.batch_group;
            if (group->batch && group->batch->IsValid() && binding.instance < group->capacity)
                group->batch->SetInstanceEnabled(binding.instance, false);
        }
        binding.active = false;
    }

    void ImpostorComponentSystem::RemoveLodBinding(Binding &binding)
    {
        if (lod_system_ && binding.lod_binding != UINT32_MAX)
            lod_system_->RemoveBinding(binding.lod_binding);
        binding.lod_binding = UINT32_MAX;
    }

    bool ImpostorComponentSystem::SyncLodBinding(Binding &binding,
                                                 const ImpostorComponent &component,
                                                 AssetGroup *asset)
    {
        if (!lod_system_ || !world_ || !component.lod_enabled)
        {
            RemoveLodBinding(binding);
            return false;
        }
        const EntityID model_entity = component.lod_model_entity.IsValid()
            ? component.lod_model_entity : binding.identity.entity;
        ImpostorLodConfig config;
        config.enter_screen_ratio = component.lod_enter_screen_ratio;
        config.exit_screen_ratio = component.lod_exit_screen_ratio;
        config.enable_dither_crossfade = component.lod_enable_dither_crossfade;
        if (!config.IsValid() || !model_entity.IsValid() || !world_->GetEntity(model_entity)
         || !asset || !asset->snapshot || !asset->snapshot->IsValid()
         || !binding.active || !binding.batch_group || !binding.batch_group->batch
         || !binding.batch_group->batch->IsValid()
         || binding.instance == UINT32_MAX || binding.instance >= binding.batch_group->capacity)
        {
            RemoveLodBinding(binding);
            return false;
        }
        ImpostorBillboardBatch *batch = binding.batch_group->batch;
        if (binding.lod_binding != UINT32_MAX)
        {
            if (!lod_system_->RetargetBinding(binding.lod_binding, batch, binding.instance,
                                              model_entity, config))
            {
                RemoveLodBinding(binding);
                return false;
            }
            return true;
        }
        const uint32_t index = lod_system_->AddBinding(batch, binding.instance,
                                                       model_entity, config);
        if (index == UINT32_MAX)
            return false;
        binding.lod_binding = index;
        return true;
    }

    void ImpostorComponentSystem::ReleaseBindingSlot(Binding &binding)
    {
        if (binding.batch_group && binding.instance != UINT32_MAX)
        {
            BatchGroup *group = binding.batch_group;
            if (group->batch && group->batch->IsValid() && binding.instance < group->capacity)
                group->batch->SetInstanceEnabled(binding.instance, false);
            group->free_slots.Add(binding.instance);
        }
        binding.batch_group = nullptr;
        binding.instance = UINT32_MAX;
        binding.active = false;
    }

    bool ImpostorComponentSystem::EnsureBatchCapacity(BatchGroup &group, const uint32_t needed)
    {
        if (group.batch && group.batch->IsValid() && group.capacity >= needed)
            return true;
        if (!group.snapshot || !group.snapshot->IsValid() || !graphics_ || !pipeline_)
            return false;

        const uint32_t new_capacity = needed < 4u ? 4u : needed;
        // 候选批完整建立并恢复全部活跃行后才提交；失败时旧批、容量与自由槽保持不变。
        SharedPtr<ImpostorBillboardBatch> batch(new ImpostorBillboardBatch(
            graphics_, pipeline_, group.snapshot, "ImpostorComponent", new_capacity));
        if (!batch->IsValid())
            return false;
        batch->SetMissingViewPolicy(group.missing_policy, group.missing_max_angle_deg);
        for (uint32_t i = 0u; i < new_capacity; ++i)
        {
            if (batch->AddInstance(glm::mat4(1.0f)) != i)
                return false;
            batch->SetInstanceEnabled(i, false);
        }
        if (group.batch && group.batch->IsValid())
        {
            const uint32_t copy_count = group.capacity < new_capacity ? group.capacity : new_capacity;
            for (uint32_t i = 0u; i < copy_count; ++i)
            {
                const auto *state = group.batch->GetViewInstanceState(0u, i);
                if (!state)
                    continue;
                batch->SetInstanceTransform(i, state->model_to_world);
                batch->SetInstancePolicy(i, state->outside_policy);
            }
        }
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding *b = bindings_[i];
            if (b && b->batch_group == &group && b->active && b->instance < new_capacity)
                batch->SetInstanceEnabled(b->instance, true);
        }
        group.batch = batch;
        group.capacity = new_capacity;
        return true;
    }

    void ImpostorComponentSystem::RemoveEmptyGroups()
    {
        for (int bi = batch_groups_.GetCount() - 1; bi >= 0; --bi)
        {
            BatchGroup *group = batch_groups_[bi];
            bool referenced = false;
            for (int i = 0; i < bindings_.GetCount() && !referenced; ++i)
                if (bindings_[i] && bindings_[i]->batch_group == group)
                    referenced = true;
            const bool current = group && group->asset && group->asset->snapshot.get() == group->snapshot.get();
            if (referenced && current)
                continue;
            for (int i = 0; i < bindings_.GetCount(); ++i)
                if (bindings_[i] && bindings_[i]->batch_group == group)
                    ReleaseBindingSlot(*bindings_[i]);
            batch_groups_.DeleteOwnedElementAtPosition(bi);
        }
        for (int gi = groups_.GetCount() - 1; gi >= 0; --gi)
        {
            AssetGroup *group = groups_[gi];
            bool referenced = false;
            for (int bi = 0; bi < bindings_.GetCount() && !referenced; ++bi)
                if (bindings_[bi] && bindings_[bi]->asset == group)
                    referenced = true;
            if (!referenced)
            {
                ReleaseGeneratedSubscription(*group);
                groups_.DeleteOwnedElementAtPosition(gi);
            }
        }
    }

    void ImpostorComponentSystem::UpdateGeneratedDemand(AssetGroup &group)
    {
        if (group.key.kind != ImpostorSourceKind::Generated
         || group.demand_ticket == 0u || group.key.layer_count == 0u || !graphics_)
            return;
        scene::impostor::ImpostorDemandCoordinator *coord = graphics_->PeekImpostorDemandCoordinator();
        if (!coord)
            return;

        uint32_t words[scene::impostor::kImpostorDemandWordCount] = {};
        bool any_missing = false;
        const bool has_snapshot = group.snapshot && group.snapshot->IsValid();
        if (!has_snapshot || group.key.full_bake)
        {
            // 尚无快照或声明 Full 烘焙：请求尚未就绪的全部布局视角。
            for (uint32_t layer = 0u; layer < group.key.layer_count; ++layer)
            {
                if (layer >= scene::impostor::kImpostorDemandMaxLayers)
                    break;
                if (has_snapshot && group.snapshot->IsViewReady(layer))
                    continue;
                words[layer >> 5u] |= 1u << (layer & 31u);
                any_missing = true;
            }
        }
        else
        {
            // 仅从当前可见且活跃的实例收集缺失层位图；隐藏/禁用不产生需求。
            for (int i = 0; i < bindings_.GetCount(); ++i)
            {
                Binding &b = *bindings_[i];
                if (b.asset != &group || !b.active || !b.batch_group
                 || b.batch_group->asset != &group)
                    continue;
                ImpostorBillboardBatch *batch = b.batch_group->batch;
                if (!batch || !batch->IsValid() || b.instance == UINT32_MAX
                 || b.instance >= b.batch_group->capacity)
                    continue;
                const auto *state = batch->GetViewInstanceState(0u, b.instance);
                if (!state || !state->fallback_to_model
                 || state->reason != scene::impostor::ImpostorStatusReason::ResourceNotReady)
                    continue;
                const uint32_t layer = state->quad.selection.layer;
                if (layer >= group.key.layer_count
                 || layer >= scene::impostor::kImpostorDemandMaxLayers)
                    continue;
                words[layer >> 5u] |= 1u << (layer & 31u);
                any_missing = true;
            }
        }
        if (any_missing)
            coord->SetSubscriptionDemand(producer_domain_, group.demand_ticket,
                                         words, group.key.layer_count);
        else
            coord->ClearSubscriptionDemand(producer_domain_, group.demand_ticket);
    }

    bool ImpostorComponentSystem::BindSlot(Binding &binding, AssetGroup *asset, BatchGroup &group)
    {
        const bool take_free = group.free_slots.GetCount() > 0;
        const uint32_t slot = take_free
            ? group.free_slots[group.free_slots.GetCount() - 1]
            : group.next_slot;
        // 容量不足先以候选批扩容；失败不消耗自由槽也不推进 next_slot，下一轮可重试。
        if (!EnsureBatchCapacity(group, slot + 1u))
            return false;
        if (take_free)
            group.free_slots.Resize(group.free_slots.GetCount() - 1);
        else
            group.next_slot = slot + 1u;
        binding.asset = asset;
        binding.batch_group = &group;
        binding.instance = slot;
        binding.active = true;
        if (group.batch && group.batch->IsValid() && slot < group.capacity)
            group.batch->SetInstanceEnabled(slot, true);
        return true;
    }

    uint32_t ImpostorComponentSystem::Refresh()
    {
        if (!world_)
            return 0u;
        ValueArray<ImpostorComponent *> components;
        world_->GetComponents<ImpostorComponent>(components);

        // 移除已失效的组件身份绑定，回收其批内槽位；从不回写已移除的行。
        for (int i = bindings_.GetCount() - 1; i >= 0; --i)
        {
            Binding *b = bindings_[i];
            if (!ResolveComponent(b->identity))
            {
                RemoveLodBinding(*b);
                ReleaseBindingSlot(*b);
                bindings_.DeleteOwnedElementAtPosition(i);
            }
        }

        for (int ci = 0; ci < components.GetCount(); ++ci)
        {
            ImpostorComponent *component = components[ci];
            if (!component || !component->GetOwner())
                continue;
            const ComponentRow::Identity identity = component->GetIdentity(ComponentType::Impostor);
            if (!identity.IsValid() || !ResolveComponent(identity))
                continue;
            Binding *binding = nullptr;
            for (int i = 0; i < bindings_.GetCount(); ++i)
                if (bindings_[i]->identity == identity)
                { binding = bindings_[i]; break; }
            if (!binding)
            {
                binding = bindings_.Create();
                if (!binding)
                    continue;
                binding->identity = identity;
            }
            SourceKey source;
            scene::impostor::ImpostorStatusReason source_reason =
                scene::impostor::ImpostorStatusReason::None;
            const bool source_ok = ResolveSourceKey(*component, source, source_reason);
            if (source_ok
             && (!binding->source_valid || !binding->source.Matches(source)))
            {
                RemoveLodBinding(*binding);
                ReleaseBindingSlot(*binding);
                binding->asset = nullptr;
                binding->source = source;
                binding->source_valid = true;
                component->ResetRuntime();
            }
            if (!source_ok)
            {
                RemoveLodBinding(*binding);
                if (binding->source_valid || binding->asset || binding->batch_group || binding->active)
                {
                    ReleaseBindingSlot(*binding);
                    binding->asset = nullptr;
                    binding->source_valid = false;
                }
                component->visible = false;
                const bool baked_unset = component->source_kind == ImpostorSourceKind::Baked
                    && component->asset_uri.IsEmpty();
                if (!component->enabled || baked_unset)
                {
                    component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                    component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                }
                else
                {
                    component->load_state = scene::impostor::ImpostorAssetLoadState::Failed;
                    component->reason = source_reason;
                }
                continue;
            }

            const bool can_run = component->enabled && graphics_ && pipeline_;
            if (!can_run)
            {
                RemoveLodBinding(*binding);
                if (binding->active)
                    DisableBinding(*binding);
                component->visible = false;
                if (!component->enabled)
                {
                    component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                    component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                }
                continue;
            }

            // 宿主或祖先隐藏只过滤呈现与可见需求，不销毁已建立的订阅。
            const EntityID entity = identity.entity;
            if (!world_->Spatial().IsEntityVisible(entity))
            {
                RemoveLodBinding(*binding);
                if (binding->active)
                    DisableBinding(*binding);
                component->visible = false;
                continue;
            }

            AssetGroup *asset = EnsureAssetGroup(source);
            if (!asset)
            {
                component->visible = false;
                component->reason = scene::impostor::ImpostorStatusReason::OutOfMemory;
                continue;
            }
            if (binding->asset != asset)
            {
                ReleaseBindingSlot(*binding);
                binding->asset = asset;
            }
            if (asset->key.kind == ImpostorSourceKind::Baked)
            {
                if (!asset->loader)
                {
                    asset->loader = SharedPtr<scene::impostor::ImpostorAssetLoader>(
                        new scene::impostor::ImpostorAssetLoader(graphics_));
                    asset->loader->Start(asset->key.uri);
                }
            }
            else
                EnsureGeneratedSubscription(*asset);

            const SharedPtr<scene::impostor::ImpostorSnapshot> snapshot = asset->snapshot;
            if (snapshot && snapshot->IsValid())
            {
                const scene::impostor::ImpostorMissingViewPolicy policy = component->missing_policy;
                const float max_angle = NormalizeMissingAngle(component->missing_max_angle_deg);
                BatchGroup *batch_group = EnsureBatchGroup(asset, snapshot, policy, max_angle);
                if (!batch_group)
                {
                    component->visible = false;
                    component->reason = scene::impostor::ImpostorStatusReason::OutOfMemory;
                    continue;
                }
                if (binding->batch_group != batch_group || binding->instance == UINT32_MAX)
                {
                    ReleaseBindingSlot(*binding);
                    if (!BindSlot(*binding, asset, *batch_group))
                    {
                        binding->active = false;
                        component->visible = false;
                        component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                        continue;
                    }
                }
                else if (!binding->active)
                {
                    binding->active = true;
                    if (batch_group->batch && batch_group->batch->IsValid()
                     && binding->instance < batch_group->capacity)
                        batch_group->batch->SetInstanceEnabled(binding->instance, true);
                }
            }
            else
            {
                // 快照未就绪或已失效：释放批内槽位但保留资产订阅。
                RemoveLodBinding(*binding);
                if (binding->batch_group)
                    ReleaseBindingSlot(*binding);
                binding->active = true;
            }
            if (binding->active && binding->batch_group && binding->batch_group->batch
             && binding->batch_group->batch->IsValid())
            {
                const bool lod_active = SyncLodBinding(*binding, *component, asset);
                if (!lod_active && binding->instance != UINT32_MAX
                 && binding->instance < binding->batch_group->capacity)
                    binding->batch_group->batch->SetInstanceEnabled(binding->instance, true);
            }
            else
                RemoveLodBinding(*binding);
        }
        RemoveEmptyGroups();
        return static_cast<uint32_t>(bindings_.GetCount());
    }

    uint32_t ImpostorComponentSystem::Update(const scene::impostor::ImpostorBillboardCamera &camera)
    {
        return UpdateInternal(camera, nullptr, 0u, 0u);
    }

    uint32_t ImpostorComponentSystem::Update(const scene::impostor::ImpostorBillboardCamera &camera,
                                             const glm::mat4 &view_projection,
                                             const uint32_t viewport_width,
                                             const uint32_t viewport_height)
    {
        return UpdateInternal(camera, &view_projection, viewport_width, viewport_height);
    }

    uint32_t ImpostorComponentSystem::UpdateInternal(
        const scene::impostor::ImpostorBillboardCamera &camera,
        const glm::mat4 *view_projection,
        const uint32_t viewport_width,
        const uint32_t viewport_height)
    {
        Refresh();
        if (!world_ || !graphics_ || !pipeline_)
            return 0u;

        // Advance one loader per shared baked asset or poll the coordinator's
        // published snapshot per shared generated source.
        scene::impostor::ImpostorDemandCoordinator *coord =
            graphics_->PeekImpostorDemandCoordinator();
        for (int gi = 0; gi < groups_.GetCount(); ++gi)
        {
            AssetGroup *group = groups_[gi];
            if (!group)
                continue;
            if (group->key.kind == ImpostorSourceKind::Baked)
            {
                if (!group->loader)
                    continue;
                const auto state = group->loader->Update();
                if (state == scene::impostor::ImpostorAssetLoadState::Ready)
                {
                    const auto snap = group->loader->GetSnapshot();
                    group->snapshot = (snap && snap->IsValid()) ? snap : nullptr;
                }
                else
                    group->snapshot = nullptr;
                continue;
            }

            if (group->demand_shared_id != 0u && coord)
            {
                const SharedPtr<scene::impostor::ImpostorSnapshot> snap =
                    coord->GetSourceRegistry().AcquireSnapshot(group->demand_shared_id);
                group->snapshot = (snap && snap->IsValid()) ? snap : nullptr;
                if (!group->snapshot && group->demand_ticket != 0u)
                {
                    const uint64_t job_id = coord->FindSubscriptionJob(producer_domain_,
                                                                       group->demand_ticket);
                    scene::impostor::ImpostorJobInfo info;
                    if (job_id != 0u && coord->GetJobManager().GetJob(job_id, info)
                     && (info.status == scene::impostor::ImpostorStatus::Failed
                      || info.status == scene::impostor::ImpostorStatus::Cancelled))
                    {
                        group->demand_failed = true;
                        group->demand_failure_reason =
                            info.reason != scene::impostor::ImpostorStatusReason::None
                                ? info.reason
                                : (info.status == scene::impostor::ImpostorStatus::Cancelled
                                    ? scene::impostor::ImpostorStatusReason::Cancelled
                                    : scene::impostor::ImpostorStatusReason::ResourceNotReady);
                    }
                }
            }
            else
                group->snapshot = nullptr;
        }
        // 快照/策略变化在同一帧内重新对账绑定与批级分组。
        Refresh();

        uint32_t updated = 0u;
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding &b = *bindings_[i];
            const EntityID entity = b.identity.entity;
            ImpostorComponent *component = ResolveComponent(b.identity);
            if (!component)
                continue;
            if (!component->enabled || !graphics_ || !pipeline_)
            {
                component->visible = false;
                continue;
            }
            AssetGroup *asset = b.asset;
            if (!asset)
            {
                component->visible = false;
                component->ready_view_count = 0u;
                component->total_view_count = 0u;
                continue;
            }
            scene::impostor::ImpostorStatusReason state_reason =
                scene::impostor::ImpostorStatusReason::ResourceNotReady;
            const auto state = GetAssetState(*asset, state_reason);
            component->load_state = state;
            component->reason = state_reason;
            component->ready_view_count = (asset->snapshot && asset->snapshot->IsValid())
                ? asset->snapshot->GetReadyViewCount() : 0u;
            if (asset->key.kind == ImpostorSourceKind::Generated)
            {
                component->total_view_count = asset->key.layer_count;
                component->ready_channel_count = 0u;
                component->required_channel_count = 0u;
            }
            else
            {
                component->total_view_count = (asset->snapshot && asset->snapshot->IsValid())
                    ? static_cast<uint32_t>(asset->snapshot->layout.views.GetCount()) : 0u;
                component->ready_channel_count = asset->loader ? asset->loader->GetReadyChannelCount() : 0u;
                component->required_channel_count = asset->loader ? asset->loader->GetRequiredChannelCount() : 0u;
            }
            if (!world_->Spatial().IsEntityVisible(entity))
            {
                component->visible = false;
                continue;
            }
            BatchGroup *group = b.batch_group;
            if (state != scene::impostor::ImpostorAssetLoadState::Ready
             || !asset->snapshot || !asset->snapshot->IsValid()
             || !group || !group->batch || !group->batch->IsValid()
             || !b.active || b.instance == UINT32_MAX || b.instance >= group->capacity)
            {
                component->visible = false;
                continue;
            }

            const TransformAccessor ta = world_->Spatial().GetTransformByEntity(entity);
            const glm::mat4 world_matrix = ta.IsValid() ? ta.GetWorldMatrix() : glm::mat4(1.0f);
            // 实体变换作用于资产放置锚点；模型局部 bounds/framing 围绕原始局部原点。
            const glm::mat4 model_matrix = world_matrix
                * glm::translate(glm::mat4(1.0f), -asset->snapshot->anchor);
            group->batch->SetInstanceTransform(b.instance, model_matrix);
            group->batch->SetInstancePolicy(b.instance, component->outside_policy);
            if (b.lod_binding == UINT32_MAX)
                group->batch->SetInstanceEnabled(b.instance, true);
            ++updated;
        }

        // One camera update per policy/snapshot batch group, not once per entity.
        for (int gi = 0; gi < batch_groups_.GetCount(); ++gi)
        {
            BatchGroup *group = batch_groups_[gi];
            if (!group || !group->asset
             || !group->snapshot || !group->snapshot->IsValid()
             || group->asset->snapshot.get() != group->snapshot.get()
             || !group->batch || !group->batch->IsValid())
                continue;
            scene::impostor::ImpostorStatusReason reason =
                scene::impostor::ImpostorStatusReason::ResourceNotReady;
            if (GetAssetState(*group->asset, reason) == scene::impostor::ImpostorAssetLoadState::Ready)
                group->batch->UpdateForCamera(camera);
        }

        if (lod_system_ && view_projection && viewport_width > 0u && viewport_height > 0u)
            lod_system_->UpdateAll(camera, *view_projection, viewport_width, viewport_height);

        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding &b = *bindings_[i];
            ImpostorComponent *component = ResolveComponent(b.identity);
            if (component)
            {
                const ImpostorLodDecision *decision =
                    (lod_system_ && b.lod_binding != UINT32_MAX)
                        ? lod_system_->GetDecision(b.lod_binding) : nullptr;
                if (decision && component->lod_enabled)
                {
                    component->lod_impostor_selected = decision->use_impostor;
                    component->lod_model_color_visible = decision->model_color_visible;
                    component->lod_model_shadow_visible = decision->model_shadow_visible;
                    component->lod_screen_ratio = decision->screen_ratio;
                    component->lod_crossfade_alpha = decision->crossfade_alpha;
                    component->lod_in_hysteresis_band = decision->in_hysteresis_band;
                    component->lod_outside_domain = decision->outside_domain;
                }
                else
                    component->ResetLodRuntime();
            }
        }

        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding &b = *bindings_[i];
            ImpostorComponent *component = ResolveComponent(b.identity);
            if (!component)
                continue;
            if (!component->enabled)
            {
                component->visible = false;
                continue;
            }
            AssetGroup *asset = b.asset;
            BatchGroup *group = b.batch_group;
            if (!asset || !group || !group->batch || !group->batch->IsValid())
            {
                component->visible = false;
                continue;
            }
            scene::impostor::ImpostorStatusReason reason =
                scene::impostor::ImpostorStatusReason::ResourceNotReady;
            if (GetAssetState(*asset, reason) != scene::impostor::ImpostorAssetLoadState::Ready
             || !group->snapshot || !group->snapshot->IsValid()
             || !b.active || b.instance == UINT32_MAX || b.instance >= group->capacity)
            {
                component->visible = false;
                continue;
            }
            const auto *st = group->batch->GetViewInstanceState(0u, b.instance);
            component->visible = st && st->quad.draw_billboard;
            if (component->visible)
                component->reason = scene::impostor::ImpostorStatusReason::None;
            else
                component->reason = st ? st->reason : group->batch->GetLastReason();
        }

        // 汇总 Generated 共享源的缺失视角需求；隐藏/禁用实例不产生需求。
        for (int gi = 0; gi < groups_.GetCount(); ++gi)
            if (groups_[gi])
                UpdateGeneratedDemand(*groups_[gi]);
        return updated;
    }

    void ImpostorComponentSystem::Clear()
    {
        if (lod_system_)
            lod_system_->Clear();
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            bindings_[i]->lod_binding = UINT32_MAX;
            if (ImpostorComponent *component = ResolveComponent(bindings_[i]->identity))
            {
                component->visible = false;
                component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
            }
        }
        bindings_.ClearAndDeallocate();
        batch_groups_.ClearAndDeallocate();
        for (int i = 0; i < groups_.GetCount(); ++i)
            if (groups_[i])
                ReleaseGeneratedSubscription(*groups_[i]);
        groups_.ClearAndDeallocate();
    }

    uint32_t ImpostorComponentSystem::GetBindingCount() const
    {
        return static_cast<uint32_t>(bindings_.GetCount());
    }

    ImpostorObservation ImpostorComponentSystem::QueryObservation(
        const EntityID entity) const
    {
        ImpostorObservation out{};
        out.entity = entity;
        out.shared_asset_group_count = static_cast<uint32_t>(groups_.GetCount());
        if (!world_)
            return out;

        Entity *world_entity = world_->GetEntity(entity);
        if (!world_entity)
            return out;
        ImpostorComponent *component = world_->GetComponentByRow<ImpostorComponent>(
            world_entity->GetComponentRow(ComponentType::Impostor));
        if (!component)
            return out;

        const ComponentRow::Identity identity = component->GetIdentity(ComponentType::Impostor);
        if (!identity.IsValid() || !ResolveComponent(identity))
            return out;

        out.mounted = true;
        out.enabled = component->enabled;
        out.visible = component->visible;
        out.source_kind = component->source_kind;
        out.outside_policy = component->outside_policy;
        out.missing_policy = component->missing_policy;
        out.missing_max_angle_deg = component->missing_max_angle_deg;
        out.load_state = component->load_state;
        out.reason = component->reason;
        out.ready_channel_count = component->ready_channel_count;
        out.required_channel_count = component->required_channel_count;
        out.layer_count = component->total_view_count;
        out.ready_view_count = component->ready_view_count;
        out.lod_enabled = component->lod_enabled;
        out.lod_impostor_selected = component->lod_impostor_selected;
        out.lod_model_color_visible = component->lod_model_color_visible;
        out.lod_model_shadow_visible = component->lod_model_shadow_visible;
        out.lod_screen_ratio = component->lod_screen_ratio;
        out.lod_crossfade_alpha = component->lod_crossfade_alpha;
        out.lod_in_hysteresis_band = component->lod_in_hysteresis_band;
        out.lod_outside_domain = component->lod_outside_domain;

        const Binding *binding = nullptr;
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            if (bindings_[i] && bindings_[i]->identity == identity)
            {
                binding = bindings_[i];
                break;
            }
        }
        if (!binding)
            return out;

        out.bound = true;
        out.active = binding->active;
        const AssetGroup *asset = binding->asset;
        const BatchGroup *group = binding->batch_group;

        if (asset)
        {
            out.asset_group_id = asset->group_id;
            const bool valid_snapshot = asset->snapshot && asset->snapshot->IsValid();
            out.snapshot_valid = valid_snapshot;
            if (valid_snapshot)
            {
                out.snapshot_id = asset->snapshot->snapshot_id;
                out.layer_count = static_cast<uint32_t>(asset->snapshot->layout.views.GetCount());
                out.ready_view_count = asset->snapshot->GetReadyViewCount();
            }
            for (int i = 0; i < bindings_.GetCount(); ++i)
            {
                if (bindings_[i] && bindings_[i]->asset == asset)
                    ++out.asset_group_member_count;
            }
        }

        const scene::impostor::ImpostorSnapshot *observed_snapshot = nullptr;
        if (group)
        {
            out.batch_group_id = group->group_id;
            observed_snapshot = group->snapshot.get();
            if (observed_snapshot && observed_snapshot->IsValid())
                out.batch_snapshot_id = observed_snapshot->snapshot_id;
            for (int i = 0; i < bindings_.GetCount(); ++i)
            {
                if (bindings_[i] && bindings_[i]->batch_group == group)
                    ++out.batch_group_member_count;
            }
            if (group->batch && group->batch->IsValid())
            {
                out.batch_valid = true;
                out.batch_instance_count = group->batch->GetInstanceCount();
                if (binding->instance != UINT32_MAX && binding->instance < group->capacity)
                {
                    const uint32_t bound_view = group->batch->GetBoundView();
                    const uint32_t view_index = bound_view < group->batch->GetViewCount()
                        ? bound_view : 0u;
                    const ImpostorBillboardBatch::InstanceState *state =
                        group->batch->GetViewInstanceState(view_index, binding->instance);
                    if (state)
                    {
                        out.draw_billboard = state->quad.draw_billboard;
                        out.fallback_to_model = state->fallback_to_model;
                        out.view_in_domain = state->quad.selection.in_domain;
                        out.selected_layer = state->quad.layer;
                        out.blend_count = state->quad.blend_count;
                        for (uint32_t i = 0u; i < 3u; ++i)
                        {
                            out.blend_layers[i] = state->quad.blend_layers[i];
                            out.blend_weights[i] = state->quad.blend_weights[i];
                        }
                        out.world_center = state->quad.world_center;
                        if (state->reason != scene::impostor::ImpostorStatusReason::None)
                            out.reason = state->reason;
                    }
                }
            }
        }

        if (observed_snapshot && observed_snapshot->IsValid())
        {
            const uint32_t layer_count =
                static_cast<uint32_t>(observed_snapshot->layout.views.GetCount());
            out.layer_count = layer_count;
            out.selected_view_ready = out.selected_layer < layer_count
                && observed_snapshot->IsViewReady(out.selected_layer);
            out.blend_views_ready = out.blend_count <= 3u;
            for (uint32_t i = 0u; i < out.blend_count && i < 3u; ++i)
            {
                const uint32_t layer = out.blend_layers[i];
                if (layer >= layer_count || !observed_snapshot->IsViewReady(layer))
                    out.blend_views_ready = false;
            }
        }

        out.ready = out.enabled && out.active && out.load_state ==
                scene::impostor::ImpostorAssetLoadState::Ready
            && out.snapshot_valid && out.batch_valid
            && out.snapshot_id != 0u && out.batch_snapshot_id == out.snapshot_id;
        return out;
    }

    ImpostorComponentBuildSystem::ImpostorComponentBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
    }

    RenderPipelineBase *ImpostorComponentBuildSystem::GetPipeline(ECSContext *ctx)
    {
        return ctx ? ctx->PipelineRegistry().Get(InstanceRenderPipeline::kName) : nullptr;
    }

    void ImpostorComponentBuildSystem::OnBuild(RenderPipelineBase *pipeline)
    {
        if (!context)
            return;
        InstanceRenderPipeline *instance_pipeline = dynamic_cast<InstanceRenderPipeline *>(pipeline);
        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        components_.Initialize(context, graphics, instance_pipeline);
        if (!graphics || !instance_pipeline)
            return;

        const CameraSystem *camera_system = context->GetSystem<CameraSystem>().get();
        const CameraComponent *camera = camera_system ? camera_system->ResolveActiveCamera() : nullptr;
        if (!camera)
        {
            components_.Refresh();
            return;
        }
        scene::impostor::ImpostorBillboardCamera billboard;
        billboard.position = glm::vec3(camera->position.x, camera->position.y, camera->position.z);
        glm::vec3 forward(camera->forward.x, camera->forward.y, camera->forward.z);
        if (!(glm::length(forward) > 1.0e-6f))
        {
            const auto &line = camera->camera_info.view_line;
            forward = glm::vec3(line.x, line.y, line.z);
        }
        if (glm::length(forward) > 1.0e-6f)
            billboard.forward = glm::normalize(forward);
        const auto projection = camera->custom_matrices
            ? camera->custom_projection : camera->camera_info.projection;
        const auto view = camera->custom_matrices
            ? camera->custom_view : camera->camera_info.view;
        const glm::mat4 view_projection = glm::mat4(projection) * glm::mat4(view);
        // Vulkan perspective projection has m[3][2] == -1; orthographic has 0.
        billboard.orthographic = std::fabs(projection[3][2]) < 1.0e-6f;
        uint32_t viewport_width = 0u;
        uint32_t viewport_height = 0u;
        const ::hgl::render::ViewportInfo *viewport = camera->viewport_info;
        if (!viewport && camera_system)
            viewport = camera_system->GetViewportInfo();
        if (viewport)
        {
            viewport_width = viewport->GetViewportWidth();
            viewport_height = viewport->GetViewportHeight();
        }
        components_.Update(billboard, view_projection, viewport_width, viewport_height);
    }
}
