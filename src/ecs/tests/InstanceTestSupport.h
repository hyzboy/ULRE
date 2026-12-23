#pragma once

#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/components/InstanceBatchComponent.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/support/transform/TransformAccessor.h>
#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>

namespace hgl::ecs::instance_test
{
    /// Managed test fixture: every batch is an Entity + InstanceBatchComponent.
    /// It never touches pipeline internals; writes go through the formal component
    /// fields and the pipeline publishes them during its normal build phase.
    class Harness final
    {
        struct State
        {
            Entity *entity = nullptr;
            InstanceBatchComponent *component = nullptr;
            scene::InstanceBatch mirror;
            uint32_t generation = 1u;
            bool alive = false;
        };

        InstanceRenderPipeline *pipeline_ = nullptr;
        ECSContext *world_ = nullptr;
        ManagedArray<State> states_;
        ValueArray<uint32_t> free_slots_;
        uint32_t next_serial_ = 0u;

        static InstanceBatchCoverage MapCoverage(const InstanceRenderPipeline::InstanceCoverageMode mode)
        {
            switch (mode)
            {
            case InstanceRenderPipeline::InstanceCoverageMode::AlphaTest: return InstanceBatchCoverage::AlphaTest;
            case InstanceRenderPipeline::InstanceCoverageMode::Dither: return InstanceBatchCoverage::Dither;
            case InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend: return InstanceBatchCoverage::AlphaBlend;
            default: return InstanceBatchCoverage::Opaque;
            }
        }

        static InstanceRenderPipeline::InstanceCoverageMode UnmapCoverage(const InstanceBatchCoverage mode)
        {
            switch (mode)
            {
            case InstanceBatchCoverage::AlphaTest: return InstanceRenderPipeline::InstanceCoverageMode::AlphaTest;
            case InstanceBatchCoverage::Dither: return InstanceRenderPipeline::InstanceCoverageMode::Dither;
            case InstanceBatchCoverage::AlphaBlend: return InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend;
            default: return InstanceRenderPipeline::InstanceCoverageMode::Opaque;
            }
        }

        State *Resolve(const uint32_t id)
        {
            if (id >= static_cast<uint32_t>(states_.GetCount()))
                return nullptr;
            State *state = states_[static_cast<int>(id)];
            return (state && state->alive && state->component) ? state : nullptr;
        }

        const State *Resolve(const uint32_t id) const
        {
            if (id >= static_cast<uint32_t>(states_.GetCount()))
                return nullptr;
            const State *state = states_[static_cast<int>(id)];
            return (state && state->alive && state->component) ? state : nullptr;
        }

    public:
        Harness() = default;
        explicit Harness(InstanceRenderPipeline *pipeline) { Bind(pipeline); }

        void Bind(InstanceRenderPipeline *pipeline)
        {
            pipeline_ = pipeline;
            world_ = pipeline ? pipeline->GetWorld() : nullptr;
        }

        ECSContext *World() const { return world_; }
        uint32_t GetBatchCount() const { return static_cast<uint32_t>(states_.GetCount()); }

        uint32_t CreateBatch(const scene::ssbo::InstanceTransformBatchConfig &config,
                             const uint32_t capacity,
                             const char *debug_name = nullptr,
                             const bool enabled = true,
                             const InstancePrimitiveType primitive = InstancePrimitiveType::Square)
        {
            if (!pipeline_ || !world_)
                return UINT32_MAX;
            if (static_cast<uint32_t>(primitive) >= static_cast<uint32_t>(InstancePrimitiveType::Count))
                return UINT32_MAX;
            if (scene::ssbo::ValidateInstanceTransformBatch(config) != scene::ssbo::InstanceTransformModeStatus::Ok)
                return UINT32_MAX;

            AnsiString entity_name = "TestInstanceBatch.";
            entity_name += AnsiString::numberOf(next_serial_++);
            if (debug_name && debug_name[0])
                entity_name = debug_name;
            Entity *entity = world_->CreateEntity<Entity>(entity_name.c_str());
            if (!entity)
                return UINT32_MAX;
            const TransformAccessor transform = world_->Spatial().GetTransform(
                world_->Spatial().CreateTransform(entity->GetEntityID(), Mobility::Static));
            if (transform.IsValid())
                transform.SetLocalTRS(glm::vec3(0.0f), glm::quat(1.0f, 0.0f, 0.0f, 0.0f), glm::vec3(1.0f));

            InstanceBatchComponent *component = entity->AddComponent<InstanceBatchComponent>();
            if (!component)
            {
                world_->DestroyEntity(entity);
                return UINT32_MAX;
            }
            component->primitive = primitive == InstancePrimitiveType::Circle
                ? InstanceBatchPrimitive::Circle
                : (primitive == InstancePrimitiveType::Cube ? InstanceBatchPrimitive::Cube : InstanceBatchPrimitive::Square);
            component->coverage = InstanceBatchCoverage::Opaque;
            component->config = config;
            component->capacity = capacity;
            component->enabled = enabled;
            component->cast_shadow = false;
            component->receive_shadow = false;
            component->MarkDirty();

            State *state = nullptr;
            uint32_t id = UINT32_MAX;
            if (!free_slots_.IsEmpty())
            {
                id = free_slots_[free_slots_.GetCount() - 1];
                free_slots_.Delete(free_slots_.GetCount() - 1, 1);
                state = states_[static_cast<int>(id)];
                state->mirror.Reset();
            }
            else
            {
                state = states_.Create();
                id = static_cast<uint32_t>(states_.GetCount() - 1);
            }
            if (!state)
            {
                world_->DestroyEntity(entity);
                return UINT32_MAX;
            }
            state->entity = entity;
            state->component = component;
            state->alive = true;
            if (!state->mirror.Configure(config, capacity))
            {
                state->alive = false;
                state->component = nullptr;
                state->entity = nullptr;
                world_->DestroyEntity(entity);
                free_slots_.Add(id);
                return UINT32_MAX;
            }

            return id;
        }

        const scene::InstanceBatch *GetBatch(const uint32_t id) const
        {
            const State *state = Resolve(id);
            return state ? &state->mirror : nullptr;
        }

        InstancePrimitiveType GetBatchPrimitive(const uint32_t id) const
        {
            const State *state = Resolve(id);
            if (!state)
                return InstancePrimitiveType::Square;
            return state->component->primitive == InstanceBatchPrimitive::Circle
                ? InstancePrimitiveType::Circle
                : (state->component->primitive == InstanceBatchPrimitive::Cube
                    ? InstancePrimitiveType::Cube : InstancePrimitiveType::Square);
        }

        scene::render::ShadowOwnerId GetInstanceShadowOwner(const uint32_t id, const uint32_t index) const
        {
            const State *state = Resolve(id);
            if (!state || !state->entity || !pipeline_)
                return scene::render::kInvalidShadowOwnerId;
            scene::render::ShadowOwnerId owner = scene::render::kInvalidShadowOwnerId;
            if (pipeline_->QueryPublishedInstanceShadowOwner(
                    state->entity->GetEntityID(), index, owner))
                return owner;
            pipeline_->PrepareFrame();
            pipeline_->RunBuild();
            return pipeline_->QueryPublishedInstanceShadowOwner(
                state->entity->GetEntityID(), index, owner)
                ? owner : scene::render::kInvalidShadowOwnerId;
        }

        InstanceBatchComponent *GetComponent(const uint32_t id) const
        {
            const State *state = Resolve(id);
            return state ? state->component : nullptr;
        }

        bool DestroyBatch(const uint32_t id)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            state->alive = false;
            state->component = nullptr;
            Entity *entity = state->entity;
            state->entity = nullptr;
            ++state->generation;
            if (entity && world_)
                world_->DestroyEntity(entity);
            free_slots_.Add(id);
            return true;
        }

        InstanceRenderPipeline::BatchHandle GetBatchHandle(const uint32_t id) const
        {
            InstanceRenderPipeline::BatchHandle handle;
            if (id >= static_cast<uint32_t>(states_.GetCount()))
                return handle;
            const State *state = states_[static_cast<int>(id)];
            if (!state || !state->alive)
                return handle;
            handle.index = id;
            handle.generation = state->generation;
            handle.world = world_;
            return handle;
        }

        bool IsBatchHandleValid(const InstanceRenderPipeline::BatchHandle &handle) const
        {
            if (!handle.IsValid() || handle.world != world_)
                return false;
            if (handle.index >= static_cast<uint32_t>(states_.GetCount()))
                return false;
            const State *state = states_[static_cast<int>(handle.index)];
            return state && state->alive && state->generation == handle.generation;
        }

        bool ConfigureBatch(const uint32_t id,
                            const scene::ssbo::InstanceTransformBatchConfig &config,
                            const uint32_t capacity)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            if (scene::ssbo::ValidateInstanceTransformBatch(config) != scene::ssbo::InstanceTransformModeStatus::Ok)
                return false;
            if (config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize
             && state->component->card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard)
                return false;
            if (!state->mirror.Configure(config, capacity))
                return false;
            state->component->config = config;
            state->component->capacity = capacity;
            state->component->ClearRows();
            return true;
        }

        uint32_t AddBatchInstance(const uint32_t id, const scene::ssbo::InstanceTransformRow &row)
        {
            State *state = Resolve(id);
            if (!state)
                return scene::InstanceBatch::InvalidInstanceIndex;
            InstanceBatchComponent *component = state->component;
            if (static_cast<uint32_t>(component->rows.GetCount()) >= component->capacity)
                return scene::InstanceBatch::InvalidInstanceIndex;
            if (row.flags != 0u && component->config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize)
                return scene::InstanceBatch::InvalidInstanceIndex;
            if (component->config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize
             && !scene::ssbo::IsValidInstancePixelSize(row))
                return scene::InstanceBatch::InvalidInstanceIndex;
            const uint32_t mirror_index = state->mirror.AddInstance(row);
            if (mirror_index == scene::InstanceBatch::InvalidInstanceIndex)
                return scene::InstanceBatch::InvalidInstanceIndex;
            const int index = component->AddRow(row);
            if (index < 0)
                return scene::InstanceBatch::InvalidInstanceIndex;
            return static_cast<uint32_t>(index);
        }

        bool SetBatchInstance(const uint32_t id, const uint32_t index,
                              const scene::ssbo::InstanceTransformRow &row)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            InstanceBatchComponent *component = state->component;
            if (index >= static_cast<uint32_t>(component->rows.GetCount()))
                return false;
            if (row.flags != 0u && component->config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize)
                return false;
            if (component->config.size == scene::ssbo::InstanceSizeMode::FixedPixelSize
             && !scene::ssbo::IsValidInstancePixelSize(row))
                return false;
            if (!state->mirror.SetInstance(index, row))
                return false;
            return component->SetRow(index, row);
        }

        void ClearBatch(const uint32_t id)
        {
            State *state = Resolve(id);
            if (!state)
                return;
            state->mirror.Clear();
            state->component->ClearRows();
        }

        bool ReleaseBatchGPU(const uint32_t id, const char * = nullptr)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            // No GPU buffers exist on the CPU mirror/component; force candidate republish.
            state->component->MarkDirty();
            return true;
        }

        bool SetBatchTextureArray(const uint32_t id, const hgl::TextureHandle &texture)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            InstanceBatchComponent *component = state->component;
            if (!texture.IsValid()
             && (component->coverage != InstanceBatchCoverage::Opaque || component->receive_shadow))
                return false;
            component->SetTextureHandle(texture);
            return true;
        }

        void ClearBatchTextureArray(const uint32_t id)
        {
            (void)SetBatchTextureArray(id, hgl::TextureHandle{});
        }

        bool SetBatchCoverage(const uint32_t id, const InstanceRenderPipeline::InstanceCoverageMode mode)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            InstanceBatchComponent *component = state->component;
            if (mode != InstanceRenderPipeline::InstanceCoverageMode::Opaque
             && mode != InstanceRenderPipeline::InstanceCoverageMode::AlphaTest
             && mode != InstanceRenderPipeline::InstanceCoverageMode::Dither
             && mode != InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend)
                return false;
            const bool has_texture = component->texture_handle.IsValid() || !component->texture_asset_uri.IsEmpty();
            if (mode != InstanceRenderPipeline::InstanceCoverageMode::Opaque && !has_texture)
                return false;
            if (mode == InstanceRenderPipeline::InstanceCoverageMode::AlphaBlend
             && (component->cast_shadow || component->receive_shadow
              || component->card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard
              || component->card_shadow_proxy.selection == scene::render::CardShadowSelection::Body))
                return false;
            component->SetCoverage(MapCoverage(mode));
            return true;
        }

        InstanceRenderPipeline::InstanceCoverageMode GetBatchCoverage(const uint32_t id) const
        {
            const State *state = Resolve(id);
            if (!state)
                return InstanceRenderPipeline::InstanceCoverageMode::Opaque;
            return UnmapCoverage(state->component->coverage);
        }

        bool SetBatchShadowReceive(const uint32_t id, const bool enabled)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            InstanceBatchComponent *component = state->component;
            const bool has_texture = component->texture_handle.IsValid() || !component->texture_asset_uri.IsEmpty();
            if (enabled && (!has_texture || component->coverage == InstanceBatchCoverage::AlphaBlend))
                return false;
            if (component->receive_shadow != enabled)
            {
                component->receive_shadow = enabled;
                component->MarkDirty();
            }
            return true;
        }

        bool GetBatchShadowReceive(const uint32_t id) const
        {
            const State *state = Resolve(id);
            return state ? state->component->receive_shadow : false;
        }

        bool SetBatchCastShadow(const uint32_t id, const bool enabled)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            InstanceBatchComponent *component = state->component;
            if (!enabled)
            {
                if (component->cast_shadow)
                {
                    component->cast_shadow = false;
                    component->MarkDirty();
                }
                return true;
            }
            if (!InstanceRenderPipeline::SupportsReferenceViewShadowCasting(component->config)
             || component->coverage == InstanceBatchCoverage::AlphaBlend
             || component->card_shadow_proxy.selection == scene::render::CardShadowSelection::Disabled
             || component->card_shadow_proxy.selection == scene::render::CardShadowSelection::SunFacingCard)
                return false;
            if (!component->cast_shadow)
            {
                component->cast_shadow = true;
                component->MarkDirty();
            }
            return true;
        }

        bool GetBatchCastShadow(const uint32_t id) const
        {
            const State *state = Resolve(id);
            return state ? state->component->cast_shadow : false;
        }

        bool SetBatchCardShadowProxy(const uint32_t id, const scene::render::CardShadowProxyConfig &config)
        {
            State *state = Resolve(id);
            if (!state)
                return false;
            InstanceBatchComponent *component = state->component;
            const auto validation = scene::render::ValidateCardShadowProxyConfig(config);
            if (validation != scene::render::CardShadowProxyValidation::Ok)
                return false;
            if (component->coverage == InstanceBatchCoverage::AlphaBlend
             && (config.selection == scene::render::CardShadowSelection::SunFacingCard
              || config.selection == scene::render::CardShadowSelection::Body))
                return false;
            if (config.selection == scene::render::CardShadowSelection::SunFacingCard
             && component->config.size != scene::ssbo::InstanceSizeMode::World)
                return false;
            component->SetCardShadowProxy(config);
            return true;
        }

        void SetBatchEntityCardOwner(const uint32_t id, const scene::render::ShadowOwnerId owner)
        {
            State *state = Resolve(id);
            if (state)
                state->component->SetEntityCardShadowOwner(owner);
        }

        void SetBatchShadowExcludeSelf(const uint32_t id, const bool enabled)
        {
            State *state = Resolve(id);
            if (state)
                state->component->SetShadowExcludeSelf(enabled);
        }

        bool GetBatchCardShadowProxy(const uint32_t id, scene::render::CardShadowProxyConfig &out) const
        {
            const State *state = Resolve(id);
            if (!state)
                return false;
            out = state->component->card_shadow_proxy;
            return true;
        }

        void SetBatchEnabled(const uint32_t id, const bool enabled)
        {
            State *state = Resolve(id);
            if (state)
                state->component->SetEnabled(enabled);
        }

        bool SetBatchShadowProjectionOnly(const uint32_t, bool) { return false; }
        bool GetBatchShadowProjectionOnly(const uint32_t) const { return false; }

        bool SetBatchImpostorShadow(const uint32_t, bool) { return false; }
        bool GetBatchImpostorShadow(const uint32_t) const { return false; }
        bool SetBatchImpostorPBR(const uint32_t,
                                 hgl::TextureHandle, hgl::TextureHandle, hgl::TextureHandle,
                                 hgl::TextureHandle, hgl::TextureHandle, uint64_t) { return false; }
        bool SetBatchImpostorViewMeta(const uint32_t, uint64_t) { return false; }
        void ClearBatchImpostorPBR(const uint32_t) {}

        bool BindBatchGpuIndirectSource(const uint32_t, GPUCullSystem *, uint32_t, uint32_t) { return false; }
        void ClearBatchGpuIndirectSource(const uint32_t) {}
    };
}//namespace hgl::ecs::instance_test
