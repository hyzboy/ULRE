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

    ImpostorComponentSystem::AssetGroup *ImpostorComponentSystem::FindGroup(const AnsiString &uri) const
    {
        for (int i = 0; i < groups_.GetCount(); ++i)
            if (groups_[i] && groups_[i]->uri == uri)
                return groups_[i];
        return nullptr;
    }

    ImpostorComponentSystem::AssetGroup *ImpostorComponentSystem::EnsureGroup(const AnsiString &uri)
    {
        if (AssetGroup *existing = FindGroup(uri))
            return existing;
        AssetGroup *group = groups_.Create();
        if (group)
            group->uri = uri;
        return group;
    }

    void ImpostorComponentSystem::ReleaseBindingSlot(Binding &binding)
    {
        if (binding.group && binding.instance != UINT32_MAX)
        {
            AssetGroup *group = binding.group;
            if (group->batch && group->batch->IsValid() && binding.instance < group->capacity)
                group->batch->SetInstanceEnabled(binding.instance, false);
            group->free_slots.Add(binding.instance);
        }
        binding.group = nullptr;
        binding.instance = UINT32_MAX;
        binding.active = false;
    }

    bool ImpostorComponentSystem::EnsureBatchCapacity(AssetGroup &group, const uint32_t needed)
    {
        if (group.batch && group.batch->IsValid() && group.capacity >= needed)
            return true;
        if (!group.snapshot || !group.snapshot->IsValid() || !graphics_ || !pipeline_)
            return false;

        const uint32_t new_capacity = needed < 4u ? 4u : needed;
        SharedPtr<ImpostorBillboardBatch> batch(new ImpostorBillboardBatch(
            graphics_, pipeline_, group.snapshot, "ImpostorComponent", new_capacity));
        if (!batch->IsValid())
            return false;
        for (uint32_t i = 0u; i < new_capacity; ++i)
        {
            if (batch->AddInstance(glm::mat4(1.0f)) != i)
                return false;
            batch->SetInstanceEnabled(i, false);
        }
        group.batch = batch;
        group.capacity = new_capacity;
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding *b = bindings_[i];
            if (b && b->group == &group && b->active && b->instance < new_capacity)
                batch->SetInstanceEnabled(b->instance, true);
        }
        return true;
    }

    void ImpostorComponentSystem::RemoveEmptyGroups()
    {
        for (int gi = groups_.GetCount() - 1; gi >= 0; --gi)
        {
            AssetGroup *group = groups_[gi];
            bool referenced = false;
            for (int bi = 0; bi < bindings_.GetCount() && !referenced; ++bi)
                if (bindings_[bi] && bindings_[bi]->group == group)
                    referenced = true;
            if (!referenced)
                groups_.DeleteAt(gi);
        }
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
                {
                    if (binding->group && binding->group->batch && binding->group->batch->IsValid()
                     && binding->instance < binding->group->capacity)
                        binding->group->batch->SetInstanceEnabled(binding->instance, false);
                    binding->active = false;
                }
                component->visible = false;
                if (!component->enabled || component->asset_uri.IsEmpty())
                {
                    component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                    component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                }
                continue;
            }

            AssetGroup *group = EnsureGroup(component->asset_uri);
            if (!group)
            {
                component->visible = false;
                component->reason = scene::impostor::ImpostorStatusReason::OutOfMemory;
                continue;
            }
            if (!group->loader)
            {
                group->loader = SharedPtr<scene::impostor::ImpostorAssetLoader>(
                    new scene::impostor::ImpostorAssetLoader(graphics_));
                group->loader->Start(group->uri);
            }
            if (binding->group != group || binding->instance == UINT32_MAX)
            {
                if (binding->group && binding->group != group)
                    ReleaseBindingSlot(*binding);
                if (group->free_slots.GetCount() > 0)
                {
                    binding->instance = group->free_slots[group->free_slots.GetCount() - 1];
                    group->free_slots.Resize(group->free_slots.GetCount() - 1);
                }
                else
                {
                    binding->instance = group->next_slot++;
                }
                binding->group = group;
                binding->active = true;
                if (group->batch && group->batch->IsValid()
                 && !EnsureBatchCapacity(*group, group->next_slot))
                {
                    binding->active = false;
                    component->visible = false;
                    component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                    continue;
                }
                if (group->batch && group->batch->IsValid() && binding->instance < group->capacity)
                    group->batch->SetInstanceEnabled(binding->instance, true);
            }
            else if (!binding->active)
            {
                binding->active = true;
                if (group->batch && group->batch->IsValid() && binding->instance < group->capacity)
                    group->batch->SetInstanceEnabled(binding->instance, true);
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

        // Advance one loader per shared asset and (re)create its shared batch at most once.
        for (int gi = 0; gi < groups_.GetCount(); ++gi)
        {
            AssetGroup *group = groups_[gi];
            if (!group || !group->loader)
                continue;
            const auto state = group->loader->Update();
            if (state == scene::impostor::ImpostorAssetLoadState::Ready)
            {
                const auto snap = group->loader->GetSnapshot();
                if (snap && snap->IsValid() && (group->snapshot != snap || !group->batch))
                {
                    group->snapshot = snap;
                    group->batch = nullptr;
                    group->capacity = 0u;
                    const uint32_t needed = group->next_slot > 0u ? group->next_slot : 1u;
                    if (!EnsureBatchCapacity(*group, needed))
                        group->batch = nullptr;
                }
            }
            else
            {
                group->snapshot = nullptr;
                group->batch = nullptr;
                group->capacity = 0u;
            }
        }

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
            AssetGroup *group = b.group;
            if (!group || !group->loader)
            {
                component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                component->visible = false;
                continue;
            }
            const auto state = group->loader->GetState();
            component->load_state = state;
            component->reason = group->loader->GetReason();
            if (state != scene::impostor::ImpostorAssetLoadState::Ready
             || !group->snapshot || !group->snapshot->IsValid()
             || !group->batch || !group->batch->IsValid()
             || !b.active || b.instance == UINT32_MAX || b.instance >= group->capacity)
            {
                component->visible = false;
                continue;
            }

            const TransformAccessor ta = world_->Spatial().GetTransformByEntity(entity);
            const glm::mat4 world_matrix = ta.IsValid() ? ta.GetWorldMatrix() : glm::mat4(1.0f);
            // 实体变换作用于资产放置锚点；模型局部 bounds/framing 围绕原始局部原点。
            const glm::mat4 model_matrix = world_matrix
                * glm::translate(glm::mat4(1.0f), -group->snapshot->anchor);
            group->batch->SetMissingViewPolicy(component->missing_policy, component->missing_max_angle_deg);
            group->batch->SetInstanceTransform(b.instance, model_matrix);
            group->batch->SetInstancePolicy(b.instance, component->outside_policy);
            group->batch->SetInstanceEnabled(b.instance, true);
            ++updated;
        }

        // One camera update per shared asset batch, not once per entity.
        for (int gi = 0; gi < groups_.GetCount(); ++gi)
        {
            AssetGroup *group = groups_[gi];
            if (group && group->loader
             && group->loader->GetState() == scene::impostor::ImpostorAssetLoadState::Ready
             && group->batch && group->batch->IsValid())
                group->batch->UpdateForCamera(camera);
        }

        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding &b = *bindings_[i];
            ImpostorComponent *component = ResolveComponent(b.identity);
            if (!component || !component->enabled)
                continue;
            AssetGroup *group = b.group;
            if (!group || !group->loader || !group->batch || !group->batch->IsValid()
             || group->loader->GetState() != scene::impostor::ImpostorAssetLoadState::Ready
             || !b.active || b.instance >= group->capacity)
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
                return bindings_[i]->group ? bindings_[i]->group->batch : nullptr;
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
