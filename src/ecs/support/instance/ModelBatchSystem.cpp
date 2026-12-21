#include<hgl/ecs/support/instance/ModelBatchSystem.h>
#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/support/cull/GPUCullSystem.h>
#include<hgl/ecs/components/GPUInstancedModelBatchComponent.h>
#include<hgl/ecs/components/CameraComponent.h>
#include<hgl/ecs/systems/tick/CameraSystem.h>
#include<hgl/ecs/core/Context.h>
#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/scene/core/GraphicsContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/buffer/Buffer.h>
#include<hgl/util/hash/FNV1a.h>

#include<glm/gtc/matrix_transform.hpp>
#include<cmath>

namespace hgl::ecs
{
    namespace
    {
        bool ResolveManagedDeviceMatrixSource(scene::GraphicsContext *graphics,
                                              const GPUModelBatchMatrixSource &source,
                                              uint64_t &out_address,
                                              uint32_t &out_count)
        {
            out_address = 0u;
            out_count = 0u;
            if (!graphics || !source.IsDeclared() || !source.IsLayoutSupported()
             || !source.buffer.IsValid() || source.instance_count == 0u
             || source.instance_count > scene::kModelExpansionBatchMatrixCapacity
             || source.lease_id == 0u || source.lease_generation == 0u
             || source.topology_generation == 0u || !source.producer_completion.IsValid()
             || (source.byte_offset % 16u) != 0u)
                return false;
            vk::Device *device = graphics->GetDevice();
            scene::BufferManager *manager = graphics->GetBufferManager();
            if (!device || !manager)
                return false;
            vk::BufferBorrow borrow = manager->BorrowDeviceBuffer(source.buffer);
            if (!borrow)
                return false;
            vk::Buffer *buffer = static_cast<vk::Buffer *>(borrow.Get());
            if (!buffer)
                return false;
            const uint64_t required_bytes = static_cast<uint64_t>(source.instance_count) * 64ull;
            const uint64_t buffer_bytes = static_cast<uint64_t>(buffer->GetBufferSize());
            if (source.byte_offset > buffer_bytes
             || required_bytes > buffer_bytes - source.byte_offset)
                return false;
            const VkBuffer vk_buffer = buffer->GetBuffer();
            const uint64_t base_address = vk_buffer != VK_NULL_HANDLE
                ? device->GetBufferDeviceAddressAligned16(vk_buffer) : 0u;
            if (base_address == 0u || source.byte_offset > UINT64_MAX - base_address)
                return false;
            out_address = base_address + source.byte_offset;
            out_count = source.instance_count;
            return out_address != 0u;
        }
    }

    ModelBatchBuildSystem::ModelBatchBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        demand_producer_domain_ = scene::impostor::AllocateImpostorDemandProducerDomain();
        SetExecutionPhase(ExecutionPhase::RenderBatch);
    }

    ModelBatchBuildSystem::~ModelBatchBuildSystem()
    {
        Clear();
    }

    bool ModelBatchBuildSystem::GetDemandSubscription(const EntityID entity,
                                                       uint64_t &out_domain,
                                                       uint64_t &out_ticket,
                                                       uint64_t &out_shared_id) const
    {
        out_domain = 0u;
        out_ticket = 0u;
        out_shared_id = 0u;
        const BatchState *state = FindState(entity);
        if (!state || state->demand_subscription_ticket == 0u)
            return false;
        out_domain = state->demand_producer_domain;
        out_ticket = state->demand_subscription_ticket;
        out_shared_id = state->demand_shared_id;
        return true;
    }

    void ModelBatchBuildSystem::UnsubscribeAutoDemand(BatchState &state)
    {
        if (state.demand_subscription_ticket != 0u && context)
            if (auto *gc = context->Environment().GetGraphicsContext())
                if (auto *coord = gc->PeekImpostorDemandCoordinator())
                    coord->Unsubscribe(state.demand_producer_domain,
                                      state.demand_subscription_ticket);
        state.demand_producer_domain = 0u;
        state.demand_subscription_ticket = 0u;
        state.demand_shared_id = 0u;
        state.demand_source_key = 0u;
        state.demand_layer_count = 0u;
    }

    void ModelBatchBuildSystem::DestroyState(BatchState &state)
    {
        if (state.billboard)
        {
            state.billboard->SetEnabled(false);
            state.billboard = nullptr;
        }
        state.loader = nullptr;
        state.snapshot = nullptr;
        state.capacity = 0u;
        state.states.Clear();
        state.shadow_impostor_slots.Clear();
        state.id_states.Clear();
        state.next_id_states.Clear();
        state.stable_id_mode = false;
        state.state_count = 0u;
        ClearCameraLodStates(state);
        state.upload_state = ModelBatchUploadState::NotBatch;
    }

    void ModelBatchBuildSystem::ReleaseAutoViewMeta(BatchState &state)
    {
        if (state.auto_view_meta_handle.IsValid())
        {
            if (context)
            {
                if (scene::GraphicsContext *gc = context->Environment().GetGraphicsContext())
                {
                    if (scene::BufferManager *bm = gc->GetBufferManager())
                        bm->ReleaseDeviceBuffer(state.auto_view_meta_handle);
                }
            }
            state.auto_view_meta_handle = BufferHandle{};
        }
        state.auto_view_meta_addr = 0u;
        state.auto_view_meta_layout_version = 0u;
        state.auto_view_meta_valid = false;
    }

    void ModelBatchBuildSystem::ClearCameraLodStates(BatchState &state)
    {
        state.camera_lod_states.Clear();
        state.active_camera_entity = EntityID::Invalid();
    }

    void ModelBatchBuildSystem::SwitchCameraLodState(BatchState &state, const EntityID camera_entity)
    {
        if (!camera_entity.IsValid())
            return;
        if (state.active_camera_entity == camera_entity)
            return;
        auto copy_states = [](const ValueArray<uint8_t> &src, ValueArray<uint8_t> &dst)
        {
            dst.Clear();
            for (int i = 0; i < src.GetCount(); ++i)
                dst.Add(src[i]);
        };
        auto copy_id_map = [](const UnorderedMap<uint64_t, uint8_t> &src,
                              UnorderedMap<uint64_t, uint8_t> &dst)
        {
            dst.Clear();
            for (const auto &kv : src)
                dst.Add(kv.first, kv.second);
        };
        auto find_entry = [&](const EntityID key) -> CameraLodState *
        {
            for (int i = 0; i < state.camera_lod_states.GetCount(); ++i)
                if (state.camera_lod_states[i] && state.camera_lod_states[i]->camera_entity == key)
                    return state.camera_lod_states[i];
            return nullptr;
        };
        if (state.active_camera_entity.IsValid())
        {
            CameraLodState *current = find_entry(state.active_camera_entity);
            if (!current)
            {
                current = new CameraLodState();
                current->camera_entity = state.active_camera_entity;
                if (state.camera_lod_states.GetCount() >= 8)
                    state.camera_lod_states.DeleteAt(0);
                state.camera_lod_states.Add(current);
            }
            copy_states(state.states, current->states);
            copy_id_map(state.id_states, current->id_states);
            current->stable_id_mode = state.stable_id_mode;
            current->state_count = state.state_count;
        }
        if (CameraLodState *next = find_entry(camera_entity))
        {
            copy_states(next->states, state.states);
            copy_id_map(next->id_states, state.id_states);
            state.stable_id_mode = next->stable_id_mode;
            state.state_count = next->state_count;
        }
        else
        {
            state.states.Clear();
            state.id_states.Clear();
            state.next_id_states.Clear();
            state.stable_id_mode = false;
            state.state_count = 0u;
        }
        state.active_camera_entity = camera_entity;
    }

    ModelBatchSourceGenerations ModelBatchBuildSystem::GetSourceGenerations(const EntityID entity) const
    {
        const BatchState *state = FindState(entity);
        ModelBatchSourceGenerations out;
        if (state)
        {
            out.binding_generation = state->binding_generation;
            out.snapshot_generation = state->snapshot_generation;
        }
        return out;
    }

    bool ModelBatchBuildSystem::GetAutoSourceInput(const EntityID entity,
                                                   scene::impostor::ImpostorAutoSourceInput &out_input) const
    {
        const BatchState *state = FindState(entity);
        if (!state || !state->has_auto_source_input)
            return false;
        out_input = state->auto_source_input;
        return true;
    }

    const scene::impostor::ImpostorDirectionState *
    ModelBatchBuildSystem::GetAutoDirectionState(const EntityID entity) const
    {
        const BatchState *state = FindState(entity);
        return state && state->has_auto_source_input && state->auto_direction_state.HasLayout()
            ? &state->auto_direction_state : nullptr;
    }

    bool ModelBatchBuildSystem::PublishAutoSourceViews(const EntityID entity,
                                                       const scene::impostor::ImpostorGenerateSpec &spec,
                                                       const scene::impostor::ImpostorViewLayout &layout,
                                                       const scene::impostor::ImpostorViewState *view_states,
                                                       const uint32_t view_state_count,
                                                       const bool required_channels_ready)
    {
        BatchState *state = FindState(entity);
        if (!state || !state->has_auto_source_input)
            return false;
        return state->auto_direction_state.PublishSnapshotViews(
            spec, layout, view_states, view_state_count, required_channels_ready);
    }

    void ModelBatchBuildSystem::Clear()
    {
        for (int i = 0; i < states_.GetCount(); ++i)
            if (states_[i])
            {
                UnsubscribeAutoDemand(*states_[i]);
                ReleaseAutoViewMeta(*states_[i]);
                DestroyState(*states_[i]);
            }
        states_.Clear();
    }

    uint32_t ModelBatchBuildSystem::GetBatchStateCount() const
    {
        uint32_t n = 0u;
        for (int i = 0; i < states_.GetCount(); ++i)
            if (states_[i])
                ++n;
        return n;
    }

    ModelBatchBuildSystem::BatchState *ModelBatchBuildSystem::FindState(const EntityID entity) const
    {
        for (int i = 0; i < states_.GetCount(); ++i)
        {
            BatchState *state = states_[i];
            if (state && state->entity == entity)
                return state;
        }
        return nullptr;
    }

    ModelBatchBuildSystem::BatchState &ModelBatchBuildSystem::EnsureState(const EntityID entity)
    {
        if (BatchState *existing = FindState(entity))
            return *existing;
        BatchState *state = new BatchState();
        state->entity = entity;
        states_.Add(state);
        return *state;
    }

    uint32_t ModelBatchBuildSystem::GetImpostorInstanceCount(const EntityID entity) const
    {
        const BatchState *state = FindState(entity);
        return state ? state->impostor_count : 0u;
    }

    uint32_t ModelBatchBuildSystem::GetModelInstanceCount(const EntityID entity) const
    {
        const BatchState *state = FindState(entity);
        return state ? state->model_count : 0u;
    }

    uint32_t ModelBatchBuildSystem::GetFallbackInstanceCount(const EntityID entity) const
    {
        const BatchState *state = FindState(entity);
        return state ? state->fallback_count : 0u;
    }

    ModelBatchUploadState ModelBatchBuildSystem::GetUploadState(const EntityID entity) const
    {
        const BatchState *state = FindState(entity);
        return state ? state->upload_state : ModelBatchUploadState::NotBatch;
    }

    bool ModelBatchBuildSystem::IsSlotImpostor(const EntityID entity, const uint32_t slot) const
    {
        const BatchState *state = FindState(entity);
        if (!state || slot >= static_cast<uint32_t>(state->states.GetCount()))
            return false;
        return state->states[static_cast<int>(slot)] != 0u;
    }

    bool ModelBatchBuildSystem::IsShadowImpostorSlot(const EntityID entity, const uint32_t slot) const
    {
        const BatchState *state = FindState(entity);
        if (!state || slot >= static_cast<uint32_t>(state->shadow_impostor_slots.GetCount()))
            return false;
        return state->shadow_impostor_slots[static_cast<int>(slot)] != 0u;
    }

    uint32_t ModelBatchBuildSystem::GetShadowImpostorSlotCount(const EntityID entity) const
    {
        const BatchState *state = FindState(entity);
        if (!state)
            return 0u;
        uint32_t n = 0u;
        for (int i = 0; i < state->shadow_impostor_slots.GetCount(); ++i)
            if (state->shadow_impostor_slots[i] != 0u)
                ++n;
        return n;
    }

    bool ModelBatchBuildSystem::RecreateBillboard(BatchState &state, scene::GraphicsContext *graphics,
                                                  InstanceRenderPipeline *pipeline, const uint32_t needed)
    {
        state.billboard = nullptr;
        state.capacity = 0u;
        if (!graphics || !pipeline || !state.snapshot || !state.snapshot->IsValid() || needed == 0u)
            return false;
        const uint32_t new_capacity = needed < 4u ? 4u : needed;
        SharedPtr<ImpostorBillboardBatch> batch(new ImpostorBillboardBatch(
            graphics, pipeline, state.snapshot, "ModelBatchLOD", new_capacity));
        if (!batch->IsValid())
            return false;
        for (uint32_t i = 0u; i < new_capacity; ++i)
        {
            if (batch->AddInstance(glm::mat4(1.0f)) != i)
                return false;
            batch->SetInstanceEnabled(i, false);
        }
        state.billboard = batch;
        state.capacity = new_capacity;
        return true;
    }

    RenderPipelineBase *ModelBatchBuildSystem::GetPipeline(ECSContext *ctx)
    {
        return ctx ? ctx->PipelineRegistry().Get(InstanceRenderPipeline::kName) : nullptr;
    }

    void ModelBatchBuildSystem::OnBuild(RenderPipelineBase *base_pipeline)
    {
        InstanceRenderPipeline *pipeline = static_cast<InstanceRenderPipeline *>(base_pipeline);
        if (!context)
            return;
        GPUCullSystem *cull = context->GetSystem<GPUCullSystem>().get();
        if (!cull)
            return;
        for (int i = 0; i < states_.GetCount(); ++i)
            if (states_[i])
                states_[i]->seen = false;

        auto &pass_scope = context->Runner().PassScope();
        const uint32_t pass_index = pass_scope.IsShadowPass() ? 1u : 0u;
        if (pass_index == 0u && context->Runner().IsImpostorDemandLiveEnabled())
            cull->PollModelBatchDemandRequests();
        cull->ResetModelBatches(pass_index);
        if (pass_scope.IsShadowPass())
        {
            // 阴影 pass 不修改主相机的 LOD/迟滞状态。普通 CSM 阴影 pass 中，主相机
            // 分类为远 Impostor 的槽位由光源方向的 shadow-only 视图投影；光源方向
            // 缺视角或资源失败时该实例回退真实模型阴影。近处模型/渐变/回退实例直接
            // 使用真实模型矩阵投影，二者互斥。
            scene::GraphicsContext *shadow_graphics = context->Environment().GetGraphicsContext();
            vk::Device *shadow_device = shadow_graphics ? shadow_graphics->GetDevice() : nullptr;
            const CameraSystem *shadow_camera_system = context->GetSystem<CameraSystem>().get();
            const CameraComponent *shadow_cam = shadow_camera_system
                ? shadow_camera_system->ResolveActiveCamera() : nullptr;
            scene::impostor::ImpostorBillboardCamera light_camera;
            bool has_light_camera = shadow_cam != nullptr;
            math::Matrix4f light_view_matrix{1.0f};
            math::Matrix4f light_proj_matrix{1.0f};
            if (shadow_cam)
            {
                // CSM 光源相机的 Component 字段不随 custom_view 更新，方向必须从
                // 实际视图矩阵提取（第三行取负 = 相机世界空间前向）。
                const glm::mat4 &light_view = shadow_cam->custom_matrices
                    ? shadow_cam->custom_view : shadow_cam->camera_info.view;
                const glm::mat4 &light_proj = shadow_cam->custom_matrices
                    ? shadow_cam->custom_projection : shadow_cam->camera_info.projection;
                light_view_matrix = light_view;
                light_proj_matrix = light_proj;
                const glm::vec3 forward = -glm::vec3(light_view[0][2], light_view[1][2], light_view[2][2]);
                light_camera.position = glm::vec3(shadow_cam->position.x, shadow_cam->position.y, shadow_cam->position.z);
                if (glm::length(forward) > 1.0e-6f)
                    light_camera.forward = glm::normalize(forward);
                else
                    has_light_camera = false;
                light_camera.orthographic = light_proj[3][3] > 0.5f;
            }
            const bool ordinary_shadow = pass_scope.IsOrdinaryShadowPass();

            if (pass_scope.HasShadowObservationOwner())
                cull->BeginModelBatchShadowObservationPass(light_view_matrix, light_proj_matrix);
            else
                cull->ClearModelBatchShadowObservationPass();

            ValueArray<GPUInstancedModelBatchComponent *> shadow_batches;
            context->GetComponents<GPUInstancedModelBatchComponent>(shadow_batches);
            for (int i = 0; i < shadow_batches.GetCount(); ++i)
            {
                GPUInstancedModelBatchComponent *batch = shadow_batches[i];
                Entity *entity = batch ? context->GetEntity(batch->GetOwnerID()) : nullptr;
                if (!batch || !entity)
                    continue;
                const EntityID eid = entity->GetEntityID();
                const uint32_t entity_index = static_cast<uint32_t>(eid.index);
                if (entity_index >= scene::kModelExpansionBatchDescCount)
                    continue;
                BatchState *state = FindState(eid);
                if (batch->template_id == 0u)
                {
                    cull->SetModelBatchEmpty(pass_index, entity_index);
                    continue;
                }
                if (batch->device_source.IsDeclared() || batch->HasConflictingMatrixSources())
                {
                    uint64_t addr = 0u;
                    uint32_t count = 0u;
                    const bool resolved = !batch->HasConflictingMatrixSources()
                        && ResolveManagedDeviceMatrixSource(shadow_graphics, batch->device_source, addr, count);
                    if (!resolved
                     || !cull->SetModelBatchExternalMatrices(pass_index, entity_index, addr, count, 0u,
                                                             batch->device_source.buffer))
                        cull->SetModelBatchEmpty(pass_index, entity_index);
                    continue;
                }
                if (batch->device_matrices)
                {
                    const VkBuffer buffer = batch->device_matrices->GetBuffer();
                    const uint64_t addr = shadow_device && buffer != VK_NULL_HANDLE
                        ? shadow_device->GetBufferDeviceAddressAligned16(buffer) : 0u;
                    if (addr == 0u
                     || !cull->SetModelBatchExternalMatrices(pass_index, entity_index, addr, batch->device_instance_count))
                        cull->SetModelBatchEmpty(pass_index, entity_index);
                    continue;
                }
                const uint32_t count = static_cast<uint32_t>(batch->cpu_matrices.GetCount());
                const math::Matrix4f *matrices = reinterpret_cast<const math::Matrix4f *>(batch->cpu_matrices.GetData());
                if (!matrices || count == 0u)
                {
                    cull->SetModelBatchEmpty(pass_index, entity_index);
                    continue;
                }
                ValueArray<math::Matrix4f> shadow_models;
                const bool use_impostor_shadow = ordinary_shadow && has_light_camera
                    && batch->impostor_cast_shadow && state && state->billboard && state->snapshot
                    && state->shadow_impostor_slots.GetCount() == static_cast<int>(count);
                if (use_impostor_shadow)
                {
                    bool any_impostor_slot = false;
                    for (uint32_t k = 0u; k < count; ++k)
                    {
                        const bool imp = state->shadow_impostor_slots[static_cast<int>(k)] != 0u;
                        state->billboard->SetInstanceShadowEnabled(k, imp);
                        any_impostor_slot = any_impostor_slot || imp;
                    }
                    bool shadow_rows_ok = any_impostor_slot;
                    if (any_impostor_slot)
                    {
                        if (!state->billboard->GetCastShadow())
                            shadow_rows_ok = state->billboard->SetCastShadow(true);
                        shadow_rows_ok = shadow_rows_ok && state->billboard->UpdateShadowForCamera(light_camera);
                    }
                    if (!shadow_rows_ok)
                    {
                        state->billboard->SetCastShadow(false);
                        for (uint32_t k = 0u; k < count; ++k)
                            shadow_models.Add(matrices[k]);
                    }
                    else
                    {
                        for (uint32_t k = 0u; k < count; ++k)
                        {
                            if (state->shadow_impostor_slots[static_cast<int>(k)] == 0u)
                            {
                                shadow_models.Add(matrices[k]);
                                continue;
                            }
                            const ImpostorBillboardBatch::InstanceState *si =
                                state->billboard->GetShadowInstanceState(k);
                            if (!si || si->fallback_to_model)
                                shadow_models.Add(matrices[k]);
                        }
                    }
                }
                else
                {
                    if (ordinary_shadow && state && state->billboard)
                    {
                        const uint32_t n = static_cast<uint32_t>(state->billboard->GetInstanceCount());
                        for (uint32_t k = 0u; k < n; ++k)
                            state->billboard->SetInstanceShadowEnabled(k, false);
                        if (state->billboard->GetCastShadow() && has_light_camera)
                            state->billboard->UpdateShadowForCamera(light_camera);
                    }
                    for (uint32_t k = 0u; k < count; ++k)
                        shadow_models.Add(matrices[k]);
                }
                if (shadow_models.GetCount() > 0u)
                {
                    if (!cull->SetModelBatchMatrices(pass_index, entity_index, shadow_models.GetData(),
                                                     static_cast<uint32_t>(shadow_models.GetCount()), nullptr))
                        cull->SetModelBatchEmpty(pass_index, entity_index);
                }
                else
                    cull->SetModelBatchEmpty(pass_index, entity_index);
            }
            return;
        }

        scene::GraphicsContext *graphics = context->Environment().GetGraphicsContext();
        vk::Device *device = graphics ? graphics->GetDevice() : nullptr;
        const CameraSystem *camera_system = context->GetSystem<CameraSystem>().get();
        const CameraComponent *camera = camera_system ? camera_system->ResolveActiveCamera() : nullptr;
        auto *rt = context->Environment().GetRenderTarget();
        const VkExtent2D viewport = rt ? rt->GetExtent() : VkExtent2D{0u, 0u};
        const glm::mat4 view_projection = camera
            ? (camera->camera_info.projection * camera->camera_info.view) : glm::mat4(1.0f);
        scene::impostor::ImpostorBillboardCamera billboard_camera;
        if (camera)
        {
            billboard_camera.position = glm::vec3(camera->position.x, camera->position.y, camera->position.z);
            glm::vec3 forward(camera->forward.x, camera->forward.y, camera->forward.z);
            if (!(glm::length(forward) > 1.0e-6f))
            {
                const auto &line = camera->camera_info.view_line;
                forward = glm::vec3(line.x, line.y, line.z);
            }
            if (glm::length(forward) > 1.0e-6f)
                billboard_camera.forward = glm::normalize(forward);
            billboard_camera.orthographic = std::fabs(camera->camera_info.projection[3][2]) < 1.0e-6f;
        }

        ValueArray<GPUInstancedModelBatchComponent *> batches;
        context->GetComponents<GPUInstancedModelBatchComponent>(batches);
        ValueArray<uint32_t> active_demand_entities;
        for (int i = 0; i < batches.GetCount(); ++i)
        {
            GPUInstancedModelBatchComponent *batch = batches[i];
            Entity *entity = batch ? context->GetEntity(batch->GetOwnerID()) : nullptr;
            if (!batch || !entity)
                continue;
            const EntityID eid = entity->GetEntityID();
            const uint32_t entity_index = static_cast<uint32_t>(eid.index);
            if (entity_index >= scene::kModelExpansionBatchDescCount)
                continue;
            active_demand_entities.Add(entity_index);
            BatchState &state = EnsureState(eid);
            state.seen = true;
            state.model_count = 0u;
            state.impostor_count = 0u;
            state.fallback_count = 0u;
            state.upload_state = ModelBatchUploadState::NotBatch;

            const ModelBatchImpostorSourceSelection impostor_source =
                ResolveModelBatchImpostorSource(*batch);
            uint8_t desired_binding_mode = 0u;
            if (impostor_source.UsesSnapshot())
                desired_binding_mode = static_cast<uint8_t>(ModelBatchImpostorSourceMode::PreResolvedSnapshot);
            else if (impostor_source.UsesBakedAssetUri())
                desired_binding_mode = static_cast<uint8_t>(ModelBatchImpostorSourceMode::BakedAssetUri);
            else if (impostor_source.IsAutoGenerate())
                desired_binding_mode = static_cast<uint8_t>(ModelBatchImpostorSourceMode::AutoGenerate);
            const AnsiString desired_binding_uri = impostor_source.UsesBakedAssetUri()
                ? batch->impostor_asset_uri : AnsiString();
            const scene::impostor::ImpostorSnapshot *desired_binding_snapshot =
                impostor_source.UsesSnapshot() ? batch->impostor_snapshot.get() : nullptr;
            const uint64_t desired_binding_snapshot_id = desired_binding_snapshot
                ? desired_binding_snapshot->snapshot_id : 0u;
            const uint64_t desired_binding_snapshot_job_id = desired_binding_snapshot
                ? desired_binding_snapshot->job_id : 0u;
            uint64_t desired_binding_auto_key = 0u;
            if (impostor_source.IsAutoGenerate())
            {
                scene::impostor::ImpostorJobRequest auto_identity;
                auto_identity.model_uri = batch->impostor_generate_model_uri;
                auto_identity.spec = batch->impostor_generate_spec;
                auto_identity.spec.strategy = scene::impostor::ImpostorGenerationStrategy::OnDemand;
                desired_binding_auto_key =
                    scene::impostor::ImpostorJobManager::ComputeRequestSourceIndexKey(auto_identity);
            }
            const bool same_binding = state.binding_initialized
                && state.binding_mode == desired_binding_mode
                && state.binding_uri == desired_binding_uri
                && state.binding_snapshot == desired_binding_snapshot
                && state.binding_snapshot_id == desired_binding_snapshot_id
                && state.binding_snapshot_job_id == desired_binding_snapshot_job_id
                && state.binding_auto_key == desired_binding_auto_key;
            if (!state.binding_initialized)
            {
                state.binding_initialized = true;
                state.binding_generation = desired_binding_mode != 0u ? 1u : 0u;
            }
            else if (!same_binding)
            {
                state.binding_generation = state.binding_generation != 0u
                    ? state.binding_generation + 1u : 1u;
            }
            state.binding_mode = desired_binding_mode;
            state.binding_uri = desired_binding_uri;
            state.binding_snapshot = desired_binding_snapshot;
            state.binding_snapshot_id = desired_binding_snapshot_id;
            state.binding_snapshot_job_id = desired_binding_snapshot_job_id;
            state.binding_auto_key = desired_binding_auto_key;

            auto clear_billboards = [&]()
            {
                if (state.billboard)
                {
                    state.billboard->SetEnabled(false);
                    const uint32_t n = static_cast<uint32_t>(state.billboard->GetInstanceCount());
                    for (uint32_t k = 0u; k < n; ++k)
                        state.billboard->SetInstanceEnabled(k, false);
                }
                state.states.Clear();
                state.shadow_impostor_slots.Clear();
                state.id_states.Clear();
                state.next_id_states.Clear();
                state.stable_id_mode = false;
                state.state_count = 0u;
                ClearCameraLodStates(state);
            };
            auto apply_bound_snapshot = [&](const SharedPtr<scene::impostor::ImpostorSnapshot> &snap)
            {
                if (state.snapshot == snap)
                    return;
                bool switched = false;
                if (state.billboard && state.capacity > 0u && snap && snap->IsValid())
                    switched = state.billboard->SetSnapshot(snap);
                if (!switched)
                {
                    state.billboard = nullptr;
                    state.capacity = 0u;
                }
                state.snapshot = snap;
                state.states.Clear();
                state.shadow_impostor_slots.Clear();
                state.id_states.Clear();
                state.next_id_states.Clear();
                state.stable_id_mode = false;
                state.state_count = 0u;
                ClearCameraLodStates(state);
                if (snap && snap->IsValid()
                 && (state.published_snapshot != snap.get()
                  || state.published_snapshot_id != snap->snapshot_id
                  || state.published_snapshot_job_id != snap->job_id))
                {
                    state.published_snapshot = snap.get();
                    state.published_snapshot_id = snap->snapshot_id;
                    state.published_snapshot_job_id = snap->job_id;
                    ++state.snapshot_generation;
                }
            };
            if ((!impostor_source.IsAutoGenerate()
                    || !context->Runner().IsImpostorDemandLiveEnabled())
             && state.demand_subscription_ticket != 0u)
                UnsubscribeAutoDemand(state);
            auto fail_batch = [&](const ModelBatchUploadState reason)
            {
                cull->SetModelBatchEmpty(pass_index, entity_index);
                clear_billboards();
                state.upload_state = reason;
                state.fallback_count = batch->GetInstanceCount();
            };
            auto stage_models = [&](const math::Matrix4f *src, const uint32_t n,
                                    const math::Vector4f *colors) -> bool
            {
                if (!cull->SetModelBatchMatrices(pass_index, entity_index, src, n, colors))
                {
                    fail_batch(ModelBatchUploadState::CapacityExceeded);
                    state.model_count = 0u;
                    state.impostor_count = 0u;
                    return false;
                }
                state.upload_state = ModelBatchUploadState::StagedCpu;
                return true;
            };
            auto setup_external_output = [&](const uint64_t matrix_addr, const uint32_t count) -> bool
            {
                const bool auto_source = impostor_source.IsAutoGenerate();
                if (auto_source
                 && (!state.has_auto_source_input
                  || !state.auto_source_input.IsReadyForClassification()
                  || !state.auto_direction_state.HasLayout()
                  || !state.auto_view_meta_valid
                  || state.auto_view_meta_addr == 0u))
                {
                    cull->InvalidateModelBatchExtension(pass_index, entity_index);
                    return true;
                }
                const auto gpu_reservation = cull->ReserveModelBatchOutput(pass_index, count, 1u);
                uint32_t gpu_submission_version = 0u;
                if (gpu_reservation.result != ModelBatchReserveResult::Ok)
                {
                    cull->InvalidateModelBatchExtension(pass_index, entity_index);
                    return false;
                }
                if (!cull->BindModelBatchGpuOutput(pass_index, entity_index, gpu_reservation,
                                                   &gpu_submission_version)
                 || gpu_submission_version == 0u)
                {
                    cull->InvalidateModelBatchExtension(pass_index, entity_index);
                    return true;
                }
                scene::ModelBatchClassifyParams params{};
                bool bounds_ready = false;
                if (auto_source)
                {
                    const scene::impostor::ImpostorBounds &b = state.auto_source_input.bounds;
                    params.bounds_min[0] = b.min.x;
                    params.bounds_min[1] = b.min.y;
                    params.bounds_min[2] = b.min.z;
                    params.bounds_min[3] = 1.0f;
                    params.bounds_max[0] = b.max.x;
                    params.bounds_max[1] = b.max.y;
                    params.bounds_max[2] = b.max.z;
                    params.bounds_max[3] = 1.0f;
                    bounds_ready = true;
                }
                else if (auto *registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr)
                {
                    if (const auto *tpl = registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                            scene::GlobalSSBOType::ModelTemplatePool, batch->template_id))
                    {
                        const math::Vector4f &c = tpl->local_bound_center_radius;
                        const math::Vector4f &e = tpl->local_bound_extents;
                        params.bounds_min[0] = c.x - e.x;
                        params.bounds_min[1] = c.y - e.y;
                        params.bounds_min[2] = c.z - e.z;
                        params.bounds_min[3] = 1.0f;
                        params.bounds_max[0] = c.x + e.x;
                        params.bounds_max[1] = c.y + e.y;
                        params.bounds_max[2] = c.z + e.z;
                        params.bounds_max[3] = 1.0f;
                        bounds_ready = (e.x > 0.0f || e.y > 0.0f || e.z > 0.0f);
                    }
                }
                params.anchor[0] = batch->impostor_local_anchor.x;
                params.anchor[1] = batch->impostor_local_anchor.y;
                params.anchor[2] = batch->impostor_local_anchor.z;
                params.anchor[3] = 1.0f;
                const bool anchor_finite = std::isfinite(params.anchor[0])
                    && std::isfinite(params.anchor[1]) && std::isfinite(params.anchor[2]);
                bounds_ready = bounds_ready && anchor_finite;
                params.flags = (bounds_ready ? 0u : scene::kModelBatchClassifyFlagBoundsMissing)
                             | (batch->enable_dither_crossfade
                                    ? scene::kModelBatchClassifyFlagCrossfade : 0u)
                             | (auto_source && batch->impostor_allow_approximate_views
                                    ? scene::kModelBatchClassifyFlagNearestReady : 0u);
                std::memcpy(params.view_projection, &view_projection,
                            sizeof(params.view_projection));
                params.view_position[0] = billboard_camera.position.x;
                params.view_position[1] = billboard_camera.position.y;
                params.view_position[2] = billboard_camera.position.z;
                params.view_position[3] = 1.0f;
                params.view_forward[0] = billboard_camera.forward.x;
                params.view_forward[1] = billboard_camera.forward.y;
                params.view_forward[2] = billboard_camera.forward.z;
                params.view_forward[3] = 0.0f;
                params.view_projection_type = billboard_camera.orthographic ? 1u : 0u;
                params.matrix_addr = matrix_addr;
                params.instance_count = count;
                params.state_capacity = count;
                params.enter_ratio = batch->lod_enter_screen_ratio;
                params.exit_ratio = batch->lod_exit_screen_ratio;
                params.viewport_width = static_cast<float>(viewport.width);
                params.viewport_height = static_cast<float>(viewport.height);
                params.nearest_ready_max_angle_deg = batch->impostor_missing_view_max_angle_deg;
                params.layout_version = scene::kModelBatchDecisionLayoutVersion;
                params.topology_generation = batch->topology_generation;
                params.command_groups_x = scene::kModelBatchProxyMeshGroupsX;
                params.submission_version = gpu_submission_version;
                const uint32_t *ready_words = nullptr;
                if (auto_source)
                {
                    params.layout_view_count = state.auto_direction_state.GetLayerCount();
                    params.view_meta_addr = state.auto_view_meta_addr;
                    ready_words = state.auto_direction_state.GetReadyBitmap().words;
                }
                if (camera)
                {
                    const EntityID cam_id = camera->GetOwnerID();
                    params.view_identity = static_cast<uint64_t>(cam_id.index)
                                         | (static_cast<uint64_t>(cam_id.generation) << 32);
                }
                {
                    hgl::hash::FNV1aHasher64 history_hasher;
                    history_hasher << uint64_t(0x4D42484953544F52ull)
                                   << uint64_t(eid.index) << uint64_t(eid.generation)
                                   << params.view_identity << params.topology_generation
                                   << static_cast<uint64_t>(state.binding_generation)
                                   << static_cast<uint64_t>(state.snapshot_generation)
                                   << static_cast<uint64_t>(state.auto_direction_spec_key)
                                   << static_cast<uint64_t>(auto_source
                                          ? state.auto_direction_state.GetLayoutVersion() : 0u)
                                   << static_cast<uint64_t>(batch->template_id)
                                   << static_cast<uint64_t>(params.layout_view_count);
                    history_hasher.AppendBytes(params.bounds_min, sizeof(params.bounds_min));
                    history_hasher.AppendBytes(params.bounds_max, sizeof(params.bounds_max));
                    history_hasher.AppendBytes(params.anchor, sizeof(params.anchor));
                    params.history_key = static_cast<uint64_t>(history_hasher);
                    if (params.history_key == 0u)
                        params.history_key = 1u;
                }
                scene::impostor::ImpostorDemandSource demand{};
                const scene::impostor::ImpostorDemandSource *demand_ptr = nullptr;
                if (auto_source && state.auto_direction_spec_key != 0u
                 && params.layout_view_count > 0u)
                {
                    demand.source_id = state.auto_direction_spec_key;
                    demand.binding_generation = static_cast<uint64_t>(state.binding_generation);
                    demand.entity_identity = static_cast<uint64_t>(eid.index)
                        | (static_cast<uint64_t>(eid.generation) << 32u);
                    demand.layout_identity = static_cast<uint64_t>(
                        state.auto_direction_state.GetLayoutVersion());
                    demand.layer_count = params.layout_view_count;
                    demand_ptr = &demand;
                }
                if (!cull->SetModelBatchClassifyParams(pass_index, entity_index, params, ready_words,
                                                       auto_source ? state.auto_view_meta_handle : BufferHandle{},
                                                       demand_ptr))
                    cull->InvalidateModelBatchExtension(pass_index, entity_index);
                return true;
            };

            if (batch->template_id == 0u)
            {
                fail_batch(ModelBatchUploadState::InvalidTemplate);
                continue;
            }
            if (impostor_source.IsAutoGenerate())
            {
                scene::impostor::ImpostorBounds candidate_bounds{};
                bool have_candidate_bounds = false;
                if (auto *registry = graphics ? graphics->GetGlobalSSBOBufferRegistry() : nullptr)
                {
                    if (const auto *tpl = registry->GetTypedRow<scene::ssbo::ModelTemplateRow>(
                            scene::GlobalSSBOType::ModelTemplatePool, batch->template_id))
                    {
                        const math::Vector4f &c = tpl->local_bound_center_radius;
                        const math::Vector4f &e = tpl->local_bound_extents;
                        have_candidate_bounds = scene::impostor::TryMakeTrustedImpostorBounds(
                            c.x, c.y, c.z, c.w, e.x, e.y, e.z, candidate_bounds);
                    }
                }
                state.auto_source_input = scene::impostor::ResolveImpostorAutoSourceInput(
                    batch->impostor_generate_model_uri, batch->impostor_generate_spec,
                    have_candidate_bounds ? &candidate_bounds : nullptr);
                state.has_auto_source_input = true;
                if (!state.auto_source_input.spec_valid)
                {
                    state.auto_direction_state = scene::impostor::ImpostorDirectionState{};
                    state.auto_direction_spec_key = 0u;
                    ReleaseAutoViewMeta(state);
                }
                else
                {
                    scene::impostor::ImpostorJobRequest direction_identity;
                    direction_identity.model_uri = batch->impostor_generate_model_uri;
                    direction_identity.spec = state.auto_source_input.spec;
                    const uint64_t direction_spec_key =
                        scene::impostor::ImpostorJobManager::ComputeRequestSourceIndexKey(direction_identity);
                    if (!state.auto_direction_state.HasLayout()
                     || state.auto_direction_spec_key != direction_spec_key)
                    {
                        UnsubscribeAutoDemand(state);
                        if (state.auto_direction_state.BuildCold(state.auto_source_input.spec))
                            state.auto_direction_spec_key = direction_spec_key;
                        else
                        {
                            state.auto_direction_state = scene::impostor::ImpostorDirectionState{};
                            state.auto_direction_spec_key = 0u;
                        }
                    }
                }

                if (!state.auto_source_input.IsReadyForClassification()
                 || !state.auto_direction_state.HasLayout())
                {
                    UnsubscribeAutoDemand(state);
                    ReleaseAutoViewMeta(state);
                }
                else
                {
                    const scene::impostor::ImpostorBounds &b = state.auto_source_input.bounds;
                    const uint64_t layout_version = state.auto_direction_state.GetLayoutVersion();
                    const bool same_bounds = state.auto_view_meta_valid
                        && state.auto_view_meta_bounds.min.x == b.min.x
                        && state.auto_view_meta_bounds.min.y == b.min.y
                        && state.auto_view_meta_bounds.min.z == b.min.z
                        && state.auto_view_meta_bounds.max.x == b.max.x
                        && state.auto_view_meta_bounds.max.y == b.max.y
                        && state.auto_view_meta_bounds.max.z == b.max.z;
                    const bool need_meta = !state.auto_view_meta_valid
                        || state.auto_view_meta_layout_version != layout_version
                        || !same_bounds;
                    if (need_meta)
                    {
                        ReleaseAutoViewMeta(state);
                        scene::BufferManager *buffer_manager = graphics ? graphics->GetBufferManager() : nullptr;
                        const scene::impostor::ImpostorViewLayout &layout =
                            state.auto_direction_state.GetLayout();
                        const int view_count = layout.views.GetCount();
                        if (buffer_manager && view_count > 0
                         && view_count <= static_cast<int>(scene::impostor::kImpostorReadyBitmapBitCount))
                        {
                            const size_t total_bytes = sizeof(scene::ModelBatchLayoutHeader)
                                + size_t(view_count) * sizeof(scene::ModelBatchViewMeta);
                            ValueArray<uint8_t> meta_bytes;
                            meta_bytes.Resize(static_cast<int>(total_bytes));
                            std::memset(meta_bytes.GetData(), 0, total_bytes);
                            scene::ModelBatchLayoutHeader header{};
                            header.distribution = static_cast<uint32_t>(layout.spec.distribution);
                            header.azimuth_count = layout.spec.azimuth_count;
                            header.elevation_count = layout.spec.elevation_count;
                            header.base_elevation_deg = layout.spec.base_elevation_deg;
                            header.min_elevation_deg = layout.spec.min_elevation_deg;
                            header.max_elevation_deg = layout.spec.max_elevation_deg;
                            header.max_angle_deg = batch->impostor_missing_view_max_angle_deg;
                            header.alpha_cutoff = state.auto_source_input.spec.alpha_cutoff;
                            std::memcpy(meta_bytes.GetData(), &header, sizeof(header));
                            bool framing_ok = true;
                            for (int vi = 0; vi < view_count; ++vi)
                            {
                                scene::impostor::ImpostorViewFraming framing{};
                                if (!scene::impostor::ComputeImpostorViewFraming(
                                        layout.views[vi], b, framing))
                                {
                                    framing_ok = false;
                                    break;
                                }
                                scene::ModelBatchViewMeta row_meta{};
                                const scene::impostor::ImpostorCaptureView &v = layout.views[vi];
                                row_meta.right[0] = v.right.x; row_meta.right[1] = v.right.y; row_meta.right[2] = v.right.z;
                                row_meta.up[0] = v.up.x; row_meta.up[1] = v.up.y; row_meta.up[2] = v.up.z;
                                row_meta.direction[0] = v.direction.x; row_meta.direction[1] = v.direction.y; row_meta.direction[2] = v.direction.z;
                                row_meta.center_half[0] = framing.center.x; row_meta.center_half[1] = framing.center.y;
                                row_meta.center_half[2] = framing.center.z; row_meta.center_half[3] = framing.half_extent;
                                row_meta.depth_range[0] = framing.depth_min; row_meta.depth_range[1] = framing.depth_max;
                                row_meta.depth_range[2] = 0.0f;
                                row_meta.depth_range[3] = state.auto_source_input.spec.alpha_cutoff;
                                std::memcpy(meta_bytes.GetData() + sizeof(header)
                                                + size_t(vi) * sizeof(scene::ModelBatchViewMeta),
                                            &row_meta, sizeof(row_meta));
                            }
                            if (framing_ok)
                            {
                                const vk::BufferUsageFlags usage =
                                    vk::BufferUsageFlagBits::eStorageBuffer
                                    | vk::BufferUsageFlagBits::eShaderDeviceAddress;
                                vk::ObjectNameBuilder name_builder("ModelBatchAutoViewMeta");
                                BufferHandle handle = buffer_manager->CreateDeviceBuffer(
                                    name_builder, usage, VkDeviceSize(total_bytes), meta_bytes.GetData(),
                                    vk::BufferAllocPolicy::Auto, vk::SharingMode::Exclusive);
                                const uint64_t addr = handle.IsValid()
                                    ? buffer_manager->GetDeviceBufferAddressAligned16(handle).Resolve() : 0u;
                                if (handle.IsValid() && addr != 0u)
                                {
                                    state.auto_view_meta_handle = handle;
                                    state.auto_view_meta_addr = addr;
                                    state.auto_view_meta_layout_version = layout_version;
                                    state.auto_view_meta_bounds = b;
                                    state.auto_view_meta_valid = true;
                                }
                                else if (handle.IsValid())
                                    buffer_manager->ReleaseDeviceBuffer(handle);
                            }
                        }
                    }

                    // Live opt-in producer wiring: register this batch's auto
                    // source with the context coordinator, feed the requested
                    // layer bitmap from GPU feedback, and bind the published
                    // snapshot. Failure/no feedback leaves the original model.
                    if (context->Runner().IsImpostorDemandLiveEnabled() && graphics)
                    {
                        if (auto *coord = graphics->GetImpostorDemandCoordinator())
                        {
                            const uint64_t producer_domain = demand_producer_domain_;
                            const uint32_t layout_layers = state.auto_direction_state.GetLayerCount();
                            if (state.demand_subscription_ticket == 0u
                             || state.demand_source_key != state.auto_direction_spec_key
                             || state.demand_layer_count != layout_layers)
                            {
                                UnsubscribeAutoDemand(state);
                                scene::impostor::ImpostorSharedSourceRequest source{};
                                source.kind = scene::impostor::ImpostorSharedSourceKind::AutoGenerate;
                                source.generate.model_uri = batch->impostor_generate_model_uri;
                                source.generate.spec = state.auto_source_input.spec;
                                const uint64_t ticket =
                                    scene::impostor::AllocateImpostorDemandSubscriptionTicket();
                                scene::impostor::ImpostorSharedSourceReason why =
                                    scene::impostor::ImpostorSharedSourceReason::None;
                                const uint64_t shared = ticket != 0u
                                    ? coord->Subscribe(producer_domain, ticket, source,
                                                       layout_layers, &why)
                                    : 0u;
                                if (shared != 0u)
                                {
                                    state.demand_producer_domain = producer_domain;
                                    state.demand_subscription_ticket = ticket;
                                    state.demand_shared_id = shared;
                                    state.demand_source_key = state.auto_direction_spec_key;
                                    state.demand_layer_count = layout_layers;
                                }
                            }
                            if (state.demand_subscription_ticket != 0u)
                            {
                                uint32_t requested[scene::impostor::kImpostorDemandWordCount] = {};
                                uint32_t requested_layers = 0u;
                                const bool live_has_request = cull->GetModelBatchDemandRequested(
                                    0u, entity_index, requested, requested_layers);
                                if (live_has_request)
                                {
                                    coord->SetSubscriptionDemand(
                                        state.demand_producer_domain,
                                        state.demand_subscription_ticket,
                                        requested, state.demand_layer_count);
                                }
                                SharedPtr<scene::impostor::ImpostorSnapshot> published =
                                    coord->GetSourceRegistry().AcquireSnapshot(state.demand_shared_id);
                                if (published && published->IsValid())
                                {
                                    if (state.auto_direction_state.PublishSnapshot(published))
                                        apply_bound_snapshot(published);
                                    else
                                    {
                                        state.snapshot = nullptr;
                                        state.billboard = nullptr;
                                        state.capacity = 0u;
                                    }
                                }
                            }
                        }
                    }
                }
            }
            else
            {
                UnsubscribeAutoDemand(state);
                state.auto_source_input = scene::impostor::ImpostorAutoSourceInput{};
                state.has_auto_source_input = false;
                state.auto_direction_state = scene::impostor::ImpostorDirectionState{};
                state.auto_direction_spec_key = 0u;
                ReleaseAutoViewMeta(state);
            }
            if (batch->device_source.IsDeclared() || batch->HasConflictingMatrixSources())
            {
                if (!(impostor_source.IsAutoGenerate() && state.demand_subscription_ticket != 0u))
                    DestroyState(state);
                state.seen = true;
                uint64_t addr = 0u;
                uint32_t count = 0u;
                const bool resolved = !batch->HasConflictingMatrixSources()
                    && ResolveManagedDeviceMatrixSource(graphics, batch->device_source, addr, count);
                if (!resolved
                 || !cull->SetModelBatchExternalMatrices(pass_index, entity_index, addr, count, 0u,
                                                         batch->device_source.buffer))
                {
                    fail_batch(ModelBatchUploadState::InvalidDeviceBuffer);
                    continue;
                }
                state.upload_state = ModelBatchUploadState::BorrowedExternal;
                state.model_count = count;
                if (!setup_external_output(addr, count))
                {
                    fail_batch(ModelBatchUploadState::CapacityExceeded);
                    state.model_count = 0u;
                    state.impostor_count = 0u;
                }
                continue;
            }

            if (batch->GetInstanceCount() == 0u)
            {
                fail_batch(ModelBatchUploadState::Empty);
                continue;
            }

            if (batch->device_matrices)
            {
                if (!(impostor_source.IsAutoGenerate() && state.demand_subscription_ticket != 0u))
                    DestroyState(state);
                state.seen = true;
                const VkBuffer buffer = batch->device_matrices->GetBuffer();
                const uint64_t addr = device && buffer != VK_NULL_HANDLE
                    ? device->GetBufferDeviceAddressAligned16(buffer) : 0u;
                if (addr == 0u
                 || !cull->SetModelBatchExternalMatrices(pass_index, entity_index, addr, batch->device_instance_count))
                {
                    fail_batch(ModelBatchUploadState::InvalidDeviceBuffer);
                    continue;
                }
                state.upload_state = ModelBatchUploadState::BorrowedExternal;
                state.model_count = batch->device_instance_count;
                if (!setup_external_output(addr, batch->device_instance_count))
                {
                    fail_batch(ModelBatchUploadState::CapacityExceeded);
                    state.model_count = 0u;
                    state.impostor_count = 0u;
                }
                continue;
            }
            const uint32_t count = static_cast<uint32_t>(batch->cpu_matrices.GetCount());
            const math::Matrix4f *matrices = reinterpret_cast<const math::Matrix4f *>(batch->cpu_matrices.GetData());
            if (!matrices || count == 0u)
            {
                fail_batch(ModelBatchUploadState::Empty);
                continue;
            }
            if (count > scene::kModelExpansionBatchMatrixCapacity)
            {
                fail_batch(ModelBatchUploadState::CapacityExceeded);
                continue;
            }

            if (!context->Spatial().IsEntityVisible(eid))
            {
                if (state.loader || state.billboard || state.snapshot)
                {
                    clear_billboards();
                    state.loader = nullptr;
                    state.snapshot = nullptr;
                    state.billboard = nullptr;
                    state.capacity = 0u;
                }
                state.uri.Clear();
                if (stage_models(matrices, count, nullptr))
                    state.model_count = count;
                continue;
            }

            const SharedPtr<scene::impostor::ImpostorSnapshot> override_snapshot =
                impostor_source.UsesSnapshot() ? batch->impostor_snapshot
                                               : SharedPtr<scene::impostor::ImpostorSnapshot>();
            const bool live_auto_snapshot = impostor_source.IsAutoGenerate()
                && state.auto_direction_state.HasLayout()
                && state.snapshot && state.snapshot->IsValid();
            const bool want_impostor = impostor_source.UsesSnapshot()
                || impostor_source.UsesBakedAssetUri() || live_auto_snapshot;
            if (!want_impostor)
            {
                if (state.loader || state.billboard || state.snapshot)
                    DestroyState(state);
                state.uri.Clear();
                if (stage_models(matrices, count, nullptr))
                {
                    state.model_count = count;
                    if (impostor_source.IsConflict())
                        state.upload_state = ModelBatchUploadState::ImpostorSourceConflict;
                    else if (impostor_source.IsAutoGenerate())
                    {
                        switch (state.auto_source_input.status)
                        {
                        case scene::impostor::ImpostorSourceInputStatus::Ok:
                            state.upload_state = ModelBatchUploadState::ImpostorAutoGenerationPending;
                            break;
                        case scene::impostor::ImpostorSourceInputStatus::SourceMissing:
                            state.upload_state = ModelBatchUploadState::ImpostorGenerateSourceMissing;
                            break;
                        case scene::impostor::ImpostorSourceInputStatus::SpecInvalid:
                            state.upload_state = ModelBatchUploadState::ImpostorGenerateSpecInvalid;
                            break;
                        case scene::impostor::ImpostorSourceInputStatus::BoundsUnavailable:
                            state.upload_state = ModelBatchUploadState::ImpostorGenerateBoundsUnavailable;
                            break;
                        default:
                            state.upload_state = ModelBatchUploadState::ImpostorSourceUnavailable;
                            break;
                        }
                    }
                    else if (impostor_source.reason != ModelBatchImpostorSourceReason::None)
                        state.upload_state = ModelBatchUploadState::ImpostorSourceUnavailable;
                }
                continue;
            }

            if (override_snapshot)
            {
                if (state.loader)
                    state.loader = nullptr;
                state.uri.Clear();
                apply_bound_snapshot(override_snapshot);
            }
            else if (live_auto_snapshot)
            {
                if (state.loader)
                    state.loader = nullptr;
                state.uri.Clear();
            }
            else
            {
                if (state.uri != batch->impostor_asset_uri)
                {
                    DestroyState(state);
                    state.uri = batch->impostor_asset_uri;
                }
                if (!state.loader)
                {
                    state.loader = SharedPtr<scene::impostor::ImpostorAssetLoader>(
                        new scene::impostor::ImpostorAssetLoader(graphics));
                    state.loader->Start(state.uri);
                }
                const auto load_state = state.loader->Update();
                if (load_state == scene::impostor::ImpostorAssetLoadState::Ready)
                {
                    const auto snap = state.loader->GetSnapshot();
                    if (snap && snap->IsValid())
                    {
                        apply_bound_snapshot(snap);
                    }
                    else
                    {
                        state.snapshot = nullptr;
                        state.billboard = nullptr;
                        state.capacity = 0u;
                    }
                }
                else
                {
                    state.snapshot = nullptr;
                    state.billboard = nullptr;
                    state.capacity = 0u;
                }
            }

            ImpostorLodConfig config;
            config.enter_screen_ratio = batch->lod_enter_screen_ratio;
            config.exit_screen_ratio = batch->lod_exit_screen_ratio;
            config.enable_dither_crossfade = batch->enable_dither_crossfade;
            const bool can_classify = camera && viewport.width > 0u && viewport.height > 0u
                && state.snapshot && state.snapshot->IsValid() && config.IsValid();
            if (!can_classify)
            {
                clear_billboards();
                if (stage_models(matrices, count, nullptr))
                    state.model_count = count;
                state.fallback_count = count;
                continue;
            }
            if (state.capacity < count)
            {
                if (!RecreateBillboard(state, graphics, pipeline, count))
                {
                    if (stage_models(matrices, count, nullptr))
                        state.model_count = count;
                    state.fallback_count = count;
                    continue;
                }
            }
            if (state.billboard)
                state.billboard->SetEnabled(true);
            SwitchCameraLodState(state, camera->GetOwnerID());
            // Hysteresis state migrates by stable instance ID when every CPU slot
            // carries a unique non-zero ID. Without IDs (or with duplicate/zero IDs)
            // it degrades to slot-positional state that resets when the count changes.
            const bool has_ids = static_cast<uint32_t>(batch->instance_ids.GetCount()) == count;
            bool use_stable_ids = has_ids;
            state.next_id_states.Clear();
            if (use_stable_ids)
            {
                for (uint32_t k = 0u; k < count; ++k)
                {
                    const uint64_t id = batch->instance_ids[static_cast<int>(k)];
                    if (id == 0u || !state.next_id_states.Add(id, 0u))
                    {
                        use_stable_ids = false;
                        state.next_id_states.Clear();
                        break;
                    }
                }
            }
            if (use_stable_ids != state.stable_id_mode)
            {
                state.states.Clear();
                state.id_states.Clear();
                state.state_count = 0u;
                state.stable_id_mode = use_stable_ids;
            }
            if (!use_stable_ids && count != state.state_count)
                state.states.Clear();
            state.state_count = count;
            while (state.states.GetCount() < static_cast<int>(count))
                state.states.Add(0u);
            if (use_stable_ids)
            {
                for (uint32_t k = 0u; k < count; ++k)
                {
                    const uint8_t *prev = state.id_states.GetValuePointer(
                        batch->instance_ids[static_cast<int>(k)]);
                    state.states[static_cast<int>(k)] = prev ? *prev : 0u;
                }
            }

            state.billboard->SetEnabled(true);
            const glm::mat4 anchor_inv = glm::translate(glm::mat4(1.0f), -state.snapshot->anchor);
            for (uint32_t k = 0u; k < count; ++k)
            {
                const glm::mat4 m = matrices[k];
                const glm::mat4 anchored = m * anchor_inv;
                float ratio = 0.0f;
                const bool ratio_valid = ComputeImpostorScreenRatio(
                    state.snapshot->bounds, anchored, view_projection, viewport.width, viewport.height, ratio);
                const bool was_impostor = state.states[static_cast<int>(k)] != 0u;
                bool use_impostor = false;
                const bool invalid_classification = !ratio_valid || !(ratio > 0.0f);
                float alpha = 0.0f;
                if (!invalid_classification)
                {
                    if (was_impostor)
                        use_impostor = ratio < config.exit_screen_ratio;
                    else
                        use_impostor = ratio <= config.enter_screen_ratio;
                    if (use_impostor)
                    {
                        alpha = 1.0f;
                        if (config.enable_dither_crossfade
                         && ratio > config.enter_screen_ratio && ratio < config.exit_screen_ratio)
                        {
                            alpha = (config.exit_screen_ratio - ratio)
                                  / (config.exit_screen_ratio - config.enter_screen_ratio);
                            if (alpha < 0.0f) alpha = 0.0f;
                            if (alpha > 1.0f) alpha = 1.0f;
                        }
                    }
                }
                const float stored_alpha = (use_impostor && config.enable_dither_crossfade
                    && alpha > 0.0f && alpha < 1.0f) ? alpha : 1.0f;
                const bool transform_ok = state.billboard->SetInstanceTransform(k, anchored);
                const bool alpha_ok = state.billboard->SetInstanceCrossfadeAlpha(k, stored_alpha);
                const bool enable_ok = state.billboard->SetInstanceEnabled(k, use_impostor);
                state.states[static_cast<int>(k)] =
                    (use_impostor && transform_ok && alpha_ok && enable_ok) ? 1u : 0u;
                if (invalid_classification)
                    ++state.fallback_count;
            }
            for (uint32_t k = count; k < state.capacity; ++k)
                state.billboard->SetInstanceEnabled(k, false);

            const bool billboard_updated = state.billboard->UpdateForCamera(billboard_camera);
            if (!billboard_updated)
            {
                uint32_t candidates = 0u;
                for (uint32_t k = 0u; k < count; ++k)
                    if (state.states[static_cast<int>(k)] != 0u)
                    {
                        ++candidates;
                        state.states[static_cast<int>(k)] = 0u;
                    }
                clear_billboards();
                state.fallback_count = candidates;
                if (stage_models(matrices, count, nullptr))
                    state.model_count = count;
                continue;
            }

            ValueArray<math::Matrix4f> model_matrices;
            ValueArray<math::Vector4f> model_colors;
            bool any_crossfade = false;
            for (uint32_t k = 0u; k < count; ++k)
            {
                const bool candidate = state.states[static_cast<int>(k)] != 0u;
                bool use_impostor = candidate;
                if (candidate)
                {
                    const ImpostorBillboardBatch::InstanceState *billboard_state =
                        state.billboard->GetInstanceState(k);
                    if (!billboard_state || billboard_state->fallback_to_model)
                    {
                        use_impostor = false;
                        state.states[static_cast<int>(k)] = 0u;
                        state.billboard->SetInstanceCrossfadeAlpha(k, 1.0f);
                        state.billboard->SetInstanceEnabled(k, false);
                        ++state.fallback_count;
                    }
                }
                if (!use_impostor)
                {
                    model_matrices.Add(matrices[k]);
                    model_colors.Add(math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f));
                    ++state.model_count;
                    continue;
                }
                const float effective_alpha = state.billboard->GetInstanceCrossfadeAlpha(k);
                if (config.enable_dither_crossfade && effective_alpha < 1.0f && effective_alpha > 0.0f)
                {
                    model_matrices.Add(matrices[k]);
                    model_colors.Add(math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f - effective_alpha));
                    ++state.model_count;
                    ++state.impostor_count;
                    any_crossfade = true;
                }
                else
                    ++state.impostor_count;
            }
            if (use_stable_ids)
            {
                for (uint32_t k = 0u; k < count; ++k)
                    state.next_id_states.Update(batch->instance_ids[static_cast<int>(k)],
                                               state.states[static_cast<int>(k)]);
                state.id_states.Clear();
                for (const auto &kv : state.next_id_states)
                    state.id_states.Add(kv.first, kv.second);
            }
            const bool want_impostor_shadow = batch->impostor_cast_shadow
                && state.impostor_count > 0u && !any_crossfade;
            if (!state.billboard->SetCastShadow(want_impostor_shadow) && batch->impostor_cast_shadow)
            {
                state.model_count = 0u;
                state.impostor_count = 0u;
                state.fallback_count = count;
                if (stage_models(matrices, count, nullptr))
                    state.model_count = count;
                state.upload_state = ModelBatchUploadState::ShadowUnsupported;
                continue;
            }
            state.shadow_impostor_slots.Clear();
            if (want_impostor_shadow)
            {
                for (uint32_t k = 0u; k < count; ++k)
                    state.shadow_impostor_slots.Add(
                        state.states[static_cast<int>(k)] != 0u ? 1u : 0u);
            }
            if (state.model_count > 0u)
                stage_models(model_matrices.GetData(), state.model_count, model_colors.GetData());
            else if (cull->SetModelBatchEmpty(pass_index, entity_index))
                state.upload_state = ModelBatchUploadState::AllImpostor;
            else
                fail_batch(ModelBatchUploadState::CapacityExceeded);
        }

        for (int i = states_.GetCount() - 1; i >= 0; --i)
        {
            BatchState *state = states_[i];
            if (state && !state->seen)
            {
                UnsubscribeAutoDemand(*state);
                ReleaseAutoViewMeta(*state);
                DestroyState(*state);
                states_.DeleteAt(i);
            }
        }
        // Release demand tickets for entity slots that disappeared from this
        // pass. Reconcile by active index set (not by old state cleanup) so a
        // recycled entity index does not accidentally drop the new owner's ticket.
        cull->ReconcileModelBatchDemandBindings(
            pass_index,
            active_demand_entities.GetCount() > 0 ? active_demand_entities.GetData() : nullptr,
            static_cast<uint32_t>(active_demand_entities.GetCount()));
    }
}
