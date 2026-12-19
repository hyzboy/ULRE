#include<hgl/ecs/support/impostor/ImpostorComponentSystem.h>
#include<hgl/ecs/components/ImpostorComponent.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/type/ValueArray.h>

namespace hgl::ecs
{
    ImpostorComponentSystem::ImpostorComponentSystem(ECSContext *world, scene::GraphicsContext *graphics,
                                                      InstanceRenderPipeline *pipeline)
        : world_(world), graphics_(graphics), pipeline_(pipeline)
    {
    }

    ImpostorComponentSystem::~ImpostorComponentSystem()
    {
        Clear();
    }

    uint32_t ImpostorComponentSystem::Refresh()
    {
        if (!world_)
            return 0u;
        ValueArray<ImpostorComponent *> components;
        world_->GetComponents<ImpostorComponent>(components);

        // 移除已不存在或已失效的组件/实体绑定。
        for (int i = bindings_.GetCount() - 1; i >= 0; --i)
        {
            Binding *b = bindings_[i];
            bool alive = false;
            for (int ci = 0; ci < components.GetCount(); ++ci)
                if (components[ci] && static_cast<ImpostorComponent *>(b->component) == components[ci]
                 && components[ci]->GetOwnerID() == b->entity
                 && world_->GetEntity(b->entity))
                { alive = true; break; }
            if (!alive)
                bindings_.DeleteAt(i);
        }

        for (int ci = 0; ci < components.GetCount(); ++ci)
        {
            ImpostorComponent *component = components[ci];
            if (!component || !component->GetOwner())
                continue;
            const EntityID eid = component->GetOwnerID();
            if (!eid.IsValid() || !world_->GetEntity(eid))
                continue;
            Binding *binding = nullptr;
            for (int i = 0; i < bindings_.GetCount(); ++i)
                if (static_cast<ImpostorComponent *>(static_cast<ImpostorComponent *>(bindings_[i]->component)) == component)
                { binding = bindings_[i]; break; }
            if (!binding)
            {
                binding = bindings_.Create();
                binding->entity = eid;
                binding->component = component;
            }
            if (binding->uri != component->asset_uri)
            {
                binding->uri = component->asset_uri;
                binding->loader = nullptr;
                binding->bound_snapshot = nullptr;
                binding->batch = nullptr;
                binding->instance = UINT32_MAX;
                component->visible = false;
            }
            if (!component->enabled || component->asset_uri.IsEmpty() || !graphics_ || !pipeline_)
                continue;
            if (!binding->uri.IsEmpty() && binding->uri == component->asset_uri && !binding->loader)
            {
                binding->loader = SharedPtr<scene::impostor::ImpostorAssetLoader>(
                    new scene::impostor::ImpostorAssetLoader(graphics_));
                binding->loader->Start(component->asset_uri);
                binding->uri = component->asset_uri;
            }
        }
        return static_cast<uint32_t>(bindings_.GetCount());
    }

    uint32_t ImpostorComponentSystem::Update(const scene::impostor::ImpostorBillboardCamera &camera)
    {
        Refresh();
        uint32_t updated = 0u;
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            Binding &b = *bindings_[i];
            ImpostorComponent *component = static_cast<ImpostorComponent *>(b.component);
            if (!component || !component->GetOwner() || component->GetOwnerID() != b.entity)
                continue;
            if (!component->enabled || !graphics_ || !pipeline_)
            {
                component->visible = false;
                continue;
            }
            if (!b.loader)
            {
                component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
                component->visible = false;
                continue;
            }
            const auto state = b.loader->Update();
            component->load_state = state;
            component->reason = b.loader->GetReason();
            if (state != scene::impostor::ImpostorAssetLoadState::Ready)
            {
                component->visible = false;
                continue;
            }
            const auto snap = b.loader->GetSnapshot();
            if (!snap || !snap->IsValid())
            {
                component->visible = false;
                component->reason = scene::impostor::ImpostorStatusReason::InvalidSpec;
                continue;
            }
            if (!b.batch || b.bound_snapshot != snap)
            {
                b.batch = SharedPtr<ImpostorBillboardBatch>(
                    new ImpostorBillboardBatch(graphics_, pipeline_, snap, "ImpostorComponent", 1u));
                b.instance = b.batch->IsValid() ? b.batch->AddInstance(glm::mat4(1.0f), component->outside_policy) : UINT32_MAX;
                b.bound_snapshot = snap;
            }
            if (!b.batch || !b.batch->IsValid() || b.instance == UINT32_MAX)
            {
                component->visible = false;
                component->reason = scene::impostor::ImpostorStatusReason::ResourceNotReady;
                continue;
            }
            b.batch->SetMissingViewPolicy(component->missing_policy, component->missing_max_angle_deg);
            // 实体位置对齐资产声明的放置锚点，旋转和缩放同时作用于模型与各视角基。
            const TransformAccessor ta = world_->Spatial().GetTransformByEntity(b.entity);
            const glm::mat4 world_matrix = ta.IsValid() ? ta.GetWorldMatrix() : glm::mat4(1.0f);
            const glm::mat4 model_matrix = world_matrix * glm::translate(glm::mat4(1.0f), -snap->anchor);
            b.batch->SetInstanceTransform(b.instance, model_matrix);
            b.batch->SetInstancePolicy(b.instance, component->outside_policy);
            b.batch->UpdateForCamera(camera);
            const auto *st = b.batch->GetViewInstanceState(0u, b.instance);
            component->visible = st && st->quad.draw_billboard;
            component->reason = st && component->visible ? scene::impostor::ImpostorStatusReason::None
                : (st ? st->reason : b.batch->GetLastReason());
            ++updated;
        }
        return updated;
    }

    void ImpostorComponentSystem::Clear()
    {
        for (int i = 0; i < bindings_.GetCount(); ++i)
        {
            if (static_cast<ImpostorComponent *>(bindings_[i]->component))
            {
                bindings_[i]->component->visible = false;
                bindings_[i]->component->load_state = scene::impostor::ImpostorAssetLoadState::Idle;
            }
            bindings_[i]->batch = nullptr;
            bindings_[i]->bound_snapshot = nullptr;
            bindings_[i]->loader = nullptr;
        }
        bindings_.ClearAndDeallocate();
    }

    uint32_t ImpostorComponentSystem::GetBindingCount() const
    {
        return static_cast<uint32_t>(bindings_.GetCount());
    }

    ImpostorBillboardBatch *ImpostorComponentSystem::GetBatch(const EntityID entity) const
    {
        for (int i = 0; i < bindings_.GetCount(); ++i)
            if (bindings_[i]->entity == entity)
                return bindings_[i]->batch;
        return nullptr;
    }
}

