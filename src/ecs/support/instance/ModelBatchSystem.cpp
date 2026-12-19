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
#include<hgl/vk/VKRenderTarget.h>
#include<hgl/vk/Device.h>
#include<hgl/vk/buffer/Buffer.h>

#include<glm/gtc/matrix_transform.hpp>
#include<cmath>

namespace hgl::ecs
{
    ModelBatchBuildSystem::ModelBatchBuildSystem(const AnsiString &name)
        : BuildSystem(name.ToStdString())
    {
        SetExecutionPhase(ExecutionPhase::RenderBatch);
    }

    ModelBatchBuildSystem::~ModelBatchBuildSystem()
    {
        Clear();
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
        state.upload_state = ModelBatchUploadState::NotBatch;
    }

    void ModelBatchBuildSystem::Clear()
    {
        for (int i = 0; i < states_.GetCount(); ++i)
            if (states_[i])
                DestroyState(*states_[i]);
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
        cull->ResetModelBatches();
        for (int i = 0; i < states_.GetCount(); ++i)
            if (states_[i])
                states_[i]->seen = false;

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
            BatchState &state = EnsureState(eid);
            state.seen = true;
            state.model_count = 0u;
            state.impostor_count = 0u;
            state.fallback_count = 0u;
            state.upload_state = ModelBatchUploadState::NotBatch;

            auto fail_batch = [&](const ModelBatchUploadState reason)
            {
                cull->SetModelBatchEmpty(entity_index);
                state.upload_state = reason;
                state.fallback_count = batch->GetInstanceCount();
            };
            auto stage_models = [&](const math::Matrix4f *src, const uint32_t n,
                                    const math::Vector4f *colors) -> bool
            {
                if (!cull->SetModelBatchMatrices(entity_index, src, n, colors))
                {
                    if (state.billboard)
                        state.billboard->SetEnabled(false);
                    fail_batch(ModelBatchUploadState::CapacityExceeded);
                    state.model_count = 0u;
                    state.impostor_count = 0u;
                    return false;
                }
                state.upload_state = ModelBatchUploadState::StagedCpu;
                return true;
            };

            if (batch->template_id == 0u)
            {
                fail_batch(ModelBatchUploadState::InvalidTemplate);
                continue;
            }
            if (batch->GetInstanceCount() == 0u)
            {
                fail_batch(ModelBatchUploadState::Empty);
                continue;
            }

            if (batch->device_matrices)
            {
                const VkBuffer buffer = batch->device_matrices->GetBuffer();
                const uint64_t addr = device && buffer != VK_NULL_HANDLE
                    ? device->GetBufferDeviceAddressAligned16(buffer) : 0u;
                if (addr == 0u
                 || !cull->SetModelBatchExternalMatrices(entity_index, addr, batch->device_instance_count))
                {
                    fail_batch(ModelBatchUploadState::InvalidDeviceBuffer);
                    continue;
                }
                state.upload_state = ModelBatchUploadState::BorrowedExternal;
                state.model_count = batch->device_instance_count;
                continue;
            }
            const uint32_t count = static_cast<uint32_t>(batch->cpu_matrices.GetCount());
            const math::Matrix4f *matrices = reinterpret_cast<const math::Matrix4f *>(batch->cpu_matrices.GetData());
            if (!matrices || count == 0u)
            {
                fail_batch(ModelBatchUploadState::Empty);
                continue;
            }

            const SharedPtr<scene::impostor::ImpostorSnapshot> override_snapshot =
                batch->impostor_snapshot && batch->impostor_snapshot->IsValid()
                    ? batch->impostor_snapshot : SharedPtr<scene::impostor::ImpostorSnapshot>();
            const bool want_impostor = override_snapshot || !batch->impostor_asset_uri.IsEmpty();
            if (!want_impostor)
            {
                if (state.loader || state.billboard || state.snapshot)
                    DestroyState(state);
                state.uri.Clear();
                if (stage_models(matrices, count, nullptr))
                    state.model_count = count;
                continue;
            }

            if (override_snapshot)
            {
                if (state.loader)
                    state.loader = nullptr;
                state.uri.Clear();
                if (state.snapshot != override_snapshot)
                {
                    state.billboard = nullptr;
                    state.capacity = 0u;
                    state.states.Clear();
                }
                state.snapshot = override_snapshot;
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
                        if (state.snapshot != snap)
                        {
                            state.snapshot = snap;
                            state.billboard = nullptr;
                            state.capacity = 0u;
                            state.states.Clear();
                        }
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
                && state.snapshot && config.IsValid();
            if (!can_classify)
            {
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
            while (state.states.GetCount() < static_cast<int>(count))
                state.states.Add(0u);

            ValueArray<math::Matrix4f> model_matrices;
            ValueArray<math::Vector4f> model_colors;
            const glm::mat4 anchor_inv = glm::translate(glm::mat4(1.0f), -state.snapshot->anchor);
            for (uint32_t k = 0u; k < count; ++k)
            {
                const glm::mat4 m = matrices[k];
                float ratio = 0.0f;
                const bool ratio_valid = ComputeImpostorScreenRatio(
                    state.snapshot->bounds, m, view_projection, viewport.width, viewport.height, ratio);
                const bool was_impostor = state.states[static_cast<int>(k)] != 0u;
                bool use_impostor = false;
                float alpha = 0.0f;
                if (ratio_valid && ratio > 0.0f)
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
                state.states[static_cast<int>(k)] = use_impostor ? 1u : 0u;
                state.billboard->SetInstanceTransform(k, m * anchor_inv);
                state.billboard->SetInstanceEnabled(k, use_impostor);
                state.billboard->SetInstanceCrossfadeAlpha(k, use_impostor ? alpha : 0.0f);
                if (!use_impostor)
                {
                    model_matrices.Add(m);
                    model_colors.Add(math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f));
                    ++state.model_count;
                }
                else if (config.enable_dither_crossfade && alpha < 1.0f && alpha > 0.0f)
                {
                    model_matrices.Add(m);
                    model_colors.Add(math::Vector4f(1.0f, 1.0f, 1.0f, 1.0f - alpha));
                    ++state.model_count;
                    ++state.impostor_count;
                }
                else
                {
                    ++state.impostor_count;
                }
            }
            for (uint32_t k = count; k < state.capacity; ++k)
                state.billboard->SetInstanceEnabled(k, false);
            state.billboard->UpdateForCamera(billboard_camera);
            if (state.model_count > 0u)
                stage_models(model_matrices.GetData(), state.model_count, model_colors.GetData());
            else if (cull->SetModelBatchEmpty(entity_index))
                state.upload_state = ModelBatchUploadState::AllImpostor;
            else
                fail_batch(ModelBatchUploadState::CapacityExceeded);
        }

        for (int i = states_.GetCount() - 1; i >= 0; --i)
        {
            BatchState *state = states_[i];
            if (state && !state->seen)
            {
                DestroyState(*state);
                states_.DeleteAt(i);
            }
        }
    }
}
