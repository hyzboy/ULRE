#include <hgl/ecs/render/SystemPhases.h>
#include<hgl/ecs/support/impostor/ImpostorComponentSystem.h>
#include<hgl/ecs/components/ImpostorComponent.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/type/ValueArray.h>
#include<cmath>

namespace hgl::ecs
{
    ImpostorComponentSystem::ImpostorComponentSystem() = default;

    ImpostorComponentSystem::ImpostorComponentSystem(ECSContext *world, scene::GraphicsContext *graphics,
                                                      InstanceRenderPipeline *pipeline)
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
        world_ = world;
        graphics_ = graphics;
        pipeline_ = pipeline;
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

    ImpostorComponentSystem::AssetGroup *ImpostorComponentSystem::FindAssetGroup(const AnsiString &uri) const
    {
        for (int i = 0; i < groups_.GetCount(); ++i)
            if (groups_[i] && groups_[i]->uri == uri)
                return groups_[i];
        return nullptr;
    }

    ImpostorComponentSystem::AssetGroup *ImpostorComponentSystem::EnsureAssetGroup(const AnsiString &uri)
    {
        if (AssetGroup *existing = FindAssetGroup(uri))
            return existing;
        AssetGroup *group = groups_.Create();
        if (group)
            group->uri = uri;
        return group;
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
            batch_groups_.DeleteAt(bi);
        }
        for (int gi = groups_.GetCount() - 1; gi >= 0; --gi)
        {
            AssetGroup *group = groups_[gi];
            bool referenced = false;
            for (int bi = 0; bi < bindings_.GetCount() && !referenced; ++bi)
                if (bindings_[bi] && bindings_[bi]->asset == group)
                    referenced = true;
            if (!referenced)
                groups_.DeleteAt(gi);
        }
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
                ReleaseBindingSlot(*b);
                bindings_.DeleteAt(i);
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
            if (binding->uri != component->asset_uri)
            {
                ReleaseBindingSlot(*binding);
                binding->asset = nullptr;
                binding->uri = component->asset_uri;
                component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                component->visible = false;
            }
            const bool can_run = component->enabled && !component->asset_uri.IsEmpty()
                              && graphics_ && pipeline_;
            if (!can_run)
            {
                if (binding->active)
                    DisableBinding(*binding);
                component->visible = false;
                if (!component->enabled || component->asset_uri.IsEmpty())
                {
                    component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                    component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                }
                continue;
            }

            // 宿主或祖先隐藏只过滤呈现，不销毁资产绑定与加载状态。
            const EntityID entity = identity.entity;
            if (!world_->Spatial().IsEntityVisible(entity))
            {
                if (binding->active)
                    DisableBinding(*binding);
                component->visible = false;
                continue;
            }

            AssetGroup *asset = EnsureAssetGroup(component->asset_uri);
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
            if (!asset->loader)
            {
                asset->loader = SharedPtr<scene::impostor::ImpostorAssetLoader>(
                    new scene::impostor::ImpostorAssetLoader(graphics_));
                asset->loader->Start(asset->uri);
            }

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
                if (binding->batch_group)
                    ReleaseBindingSlot(*binding);
                binding->active = true;
            }
        }
        RemoveEmptyGroups();
        return static_cast<uint32_t>(bindings_.GetCount());
    }

    uint32_t ImpostorComponentSystem::Update(const scene::impostor::ImpostorBillboardCamera &camera)
    {
        Refresh();
        if (!world_ || !graphics_ || !pipeline_)
            return 0u;

        // Advance one loader per shared asset; snapshot publication is shared by every
        // batch group derived from the same asset.
        for (int gi = 0; gi < groups_.GetCount(); ++gi)
        {
            AssetGroup *group = groups_[gi];
            if (!group || !group->loader)
                continue;
            const auto state = group->loader->Update();
            if (state == scene::impostor::ImpostorAssetLoadState::Ready)
            {
                const auto snap = group->loader->GetSnapshot();
                group->snapshot = (snap && snap->IsValid()) ? snap : nullptr;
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
            if (!asset || !asset->loader)
            {
                component->visible = false;
                if (!component->enabled)
                    component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                continue;
            }
            const auto state = asset->loader->GetState();
            component->load_state = state;
            component->reason = asset->loader->GetReason();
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
            group->batch->SetInstanceEnabled(b.instance, true);
            ++updated;
        }

        // One camera update per policy/snapshot batch group, not once per entity.
        for (int gi = 0; gi < batch_groups_.GetCount(); ++gi)
        {
            BatchGroup *group = batch_groups_[gi];
            if (!group || !group->asset || !group->asset->loader
             || !group->snapshot || !group->snapshot->IsValid()
             || group->asset->snapshot.get() != group->snapshot.get()
             || !group->batch || !group->batch->IsValid())
                continue;
            if (group->asset->loader->GetState() == scene::impostor::ImpostorAssetLoadState::Ready)
                group->batch->UpdateForCamera(camera);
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
            if (!asset || !asset->loader || !group || !group->batch || !group->batch->IsValid()
             || group->asset->loader->GetState() != scene::impostor::ImpostorAssetLoadState::Ready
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
        return updated;
    }

    void ImpostorComponentSystem::Clear()
    {
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            if (ImpostorComponent *component = ResolveComponent(bindings_[i]->identity))
            {
                component->visible = false;
                component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
            }
        }
        bindings_.ClearAndDeallocate();
        batch_groups_.ClearAndDeallocate();
        groups_.ClearAndDeallocate();
    }

    uint32_t ImpostorComponentSystem::GetBindingCount() const
    {
        return static_cast<uint32_t>(bindings_.GetCount());
    }

    ImpostorBillboardBatch *ImpostorComponentSystem::GetBatch(const EntityID entity) const
    {
        for (int i = 0; i < bindings_.GetCount(); ++i)
            if (bindings_[i]->identity.entity == entity && ResolveComponent(bindings_[i]->identity))
                return bindings_[i]->batch_group ? bindings_[i]->batch_group->batch : nullptr;
        return nullptr;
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
        // Vulkan perspective projection has m[3][2] == -1; orthographic has 0.
        billboard.orthographic = std::fabs(projection[3][2]) < 1.0e-6f;
        components_.Update(billboard);
    }
}
