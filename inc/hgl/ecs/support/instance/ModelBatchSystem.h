#pragma once

#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>
#include<hgl/ecs/render/vulkan/SystemExtension.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/impostor/ImpostorSourceInput.h>
#include<hgl/scene/impostor/ImpostorDirectionState.h>
#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/type/Smart.h>
#include<hgl/core/ResourceHandle.h>

namespace hgl::scene { class GraphicsContext; }

namespace hgl::ecs
{
    class InstanceRenderPipeline;
    class GPUCullSystem;
    class GPUInstancedModelBatchComponent;

    enum class ModelBatchUploadState : uint8_t
    {
        NotBatch = 0,
        Empty,
        StagedCpu,
        BorrowedExternal,
        AllImpostor,
        InvalidTemplate,
        InvalidDeviceBuffer,
        CapacityExceeded,
        ShadowUnsupported,
        ImpostorSourceConflict,
        ImpostorSourceUnavailable,
        ImpostorAutoGenerationPending,
        ImpostorGenerateSourceMissing,
        ImpostorGenerateSpecInvalid,
        ImpostorGenerateBoundsUnavailable,
    };

    struct ModelBatchSourceGenerations
    {
        uint64_t binding_generation = 0u;
        uint64_t snapshot_generation = 0u;
    };

    /// Stages CPU-authoritative model batch matrices (or exposes borrowed
    /// GPU-authoritative matrix buffers) for GPU template expansion, and drives
    /// per-instance hysteresis/crossfade into a shared Impostor billboard batch.
    class ModelBatchBuildSystem final : public BuildSystem, public IVulkanPipelineDependentSystem
    {
    public:
        explicit ModelBatchBuildSystem(const AnsiString &name = "ModelBatchBuildSystem");
        ~ModelBatchBuildSystem() override;

        void Clear();
        void ReleasePipelineDependents() override { Clear(); }
        uint32_t GetBatchStateCount() const;
        uint32_t GetImpostorInstanceCount(const EntityID entity) const;
        uint32_t GetModelInstanceCount(const EntityID entity) const;
        uint32_t GetFallbackInstanceCount(const EntityID entity) const;
        ModelBatchUploadState GetUploadState(const EntityID entity) const;
        /// 诊断：当前帧该槽位是否处于 Impostor 状态（迟滞按稳定 ID 迁移）。
        bool IsSlotImpostor(const EntityID entity, uint32_t slot) const;
        /// 诊断：主相机分类后，该槽位的阴影来源是否为光源方向 Impostor（false = 真实模型）。
        bool IsShadowImpostorSlot(const EntityID entity, uint32_t slot) const;
        uint32_t GetShadowImpostorSlotCount(const EntityID entity) const;
        /// 诊断：当前活动观察视图已推进 LOD 历史的次数（阴影先行与颜色复用合计应为每帧一次）。
        uint64_t GetLodHistoryAdvanceCount(const EntityID entity) const;
        /// 诊断：源绑定变化与发布快照版本变化分别计代。
        ModelBatchSourceGenerations GetSourceGenerations(const EntityID entity) const;
        /// 诊断：自动生成源的规范化输入、可信局部 bounds 与解析状态。
        bool GetAutoSourceInput(const EntityID entity,
                                scene::impostor::ImpostorAutoSourceInput &out_input) const;
        const scene::impostor::ImpostorDirectionState *GetAutoDirectionState(const EntityID entity) const;
        /// Per-build-system producer domain used for live demand subscriptions.
        uint64_t GetDemandProducerDomain() const { return demand_producer_domain_; }
        /// Diagnostic: current live demand binding for one entity, if any.
        bool GetDemandSubscription(const EntityID entity,
                                   uint64_t &out_domain,
                                   uint64_t &out_ticket,
                                   uint64_t &out_shared_id) const;
        /// 接入已完成的视图就绪集合：冷启动/部分就绪/全部就绪按版本原子切换。
        bool PublishAutoSourceViews(const EntityID entity,
                                    const scene::impostor::ImpostorGenerateSpec &spec,
                                    const scene::impostor::ImpostorViewLayout &layout,
                                    const scene::impostor::ImpostorViewState *view_states,
                                    uint32_t view_state_count,
                                    bool required_channels_ready);

    private:
        struct CameraLodState
        {
            EntityID camera_entity{};
            ValueArray<uint8_t> states;
            UnorderedMap<uint64_t, uint8_t> id_states;
            bool stable_id_mode = false;
            uint32_t state_count = 0u;
            bool lod_history_valid = false;
            uint64_t lod_history_outer_epoch = 0u;
            uint64_t lod_history_view_identity = 0u;
            uint64_t lod_history_logical_view_identity = 0u;
            uint64_t lod_history_advances = 0u;
            uint32_t lod_history_count = 0u;
        };

        /// Stable main-view observation inputs used for the single per-frame
        /// LOD/hysteresis decision. Shadow prepass and color pass share this
        /// decision through the per-camera history marker.
        struct ObserverLodContext
        {
            bool valid = false;
            EntityID camera_entity{};
            uint64_t outer_epoch = 0u;
            uint64_t view_identity = 0u;
            uint64_t logical_view_identity = 0u;
            uint32_t viewport_width = 0u;
            uint32_t viewport_height = 0u;
            glm::mat4 view_projection{1.0f};
            scene::impostor::ImpostorBillboardCamera camera;
        };

        struct BatchState
        {
            EntityID entity{};
            AnsiString uri;
            SharedPtr<scene::impostor::ImpostorAssetLoader> loader;
            SharedPtr<scene::impostor::ImpostorSnapshot> snapshot;
            SharedPtr<ImpostorBillboardBatch> billboard;
            uint32_t capacity = 0u;
            uint32_t state_count = 0u;
            ValueArray<uint8_t> states;
            /// 主相机分类结果中仅由阴影方向 Impostor 投影的槽位(1)；0 = 真实模型阴影。
            ValueArray<uint8_t> shadow_impostor_slots;
            UnorderedMap<uint64_t, uint8_t> id_states;
            UnorderedMap<uint64_t, uint8_t> next_id_states;
            bool stable_id_mode = false;
            uint32_t model_count = 0u;
            uint32_t impostor_count = 0u;
            uint32_t fallback_count = 0u;
            ModelBatchUploadState upload_state = ModelBatchUploadState::NotBatch;
            bool seen = false;
            bool binding_initialized = false;
            uint8_t binding_mode = 0u;
            AnsiString binding_uri;
            const scene::impostor::ImpostorSnapshot *binding_snapshot = nullptr;
            uint64_t binding_snapshot_id = 0u;
            uint64_t binding_snapshot_job_id = 0u;
            uint64_t binding_auto_key = 0u;
            uint64_t binding_generation = 0u;
            const scene::impostor::ImpostorSnapshot *published_snapshot = nullptr;
            uint64_t published_snapshot_id = 0u;
            uint64_t published_snapshot_job_id = 0u;
            uint64_t snapshot_generation = 0u;
            bool has_auto_source_input = false;
            scene::impostor::ImpostorAutoSourceInput auto_source_input;
            scene::impostor::ImpostorDirectionState auto_direction_state;
            uint64_t auto_direction_spec_key = 0u;
            BufferHandle auto_view_meta_handle{};
            uint64_t auto_view_meta_addr = 0u;
            uint64_t auto_view_meta_layout_version = 0u;
            scene::impostor::ImpostorBounds auto_view_meta_bounds{};
            bool auto_view_meta_valid = false;
            uint64_t demand_producer_domain = 0u;
            uint64_t demand_subscription_ticket = 0u;
            uint64_t demand_shared_id = 0u;
            uint64_t demand_source_key = 0u;
            uint32_t demand_layer_count = 0u;
            /// Separate immutable-channel ticket for light-direction shadow gaps.
            uint64_t demand_shadow_ticket = 0u;
            uint64_t demand_shadow_shared_id = 0u;
            uint64_t demand_shadow_source_key = 0u;
            uint32_t demand_shadow_layer_count = 0u;
            /// 每相机独立迟滞状态（最多缓存 8 个相机）；工作副本在 states/id_states。
            ManagedArray<CameraLodState> camera_lod_states;
            EntityID active_camera_entity{};
            bool lod_history_valid = false;
            uint64_t lod_history_outer_epoch = 0u;
            uint64_t lod_history_view_identity = 0u;
            uint64_t lod_history_logical_view_identity = 0u;
            uint64_t lod_history_advances = 0u;
            uint32_t lod_history_count = 0u;
            /// Shadow-slot decision provenance: slots are only consumable by the
            /// exact same outer observer generation that produced them.
            bool shadow_decision_valid = false;
            uint64_t shadow_decision_outer_epoch = 0u;
            uint64_t shadow_decision_view_identity = 0u;
            uint64_t shadow_decision_logical_view_identity = 0u;
            uint32_t shadow_decision_count = 0u;
        };

        BatchState *FindState(const EntityID entity) const;
        BatchState &EnsureState(const EntityID entity);
        void DestroyState(BatchState &state);
        void UnsubscribeAutoDemand(BatchState &state);
        void ReleaseAutoViewMeta(BatchState &state);
        void ClearCameraLodStates(BatchState &state);
        void SwitchCameraLodState(BatchState &state, EntityID camera_entity);
        bool RecreateBillboard(BatchState &state, scene::GraphicsContext *graphics,
                               InstanceRenderPipeline *pipeline, uint32_t needed);
        bool EvaluateObserverLod(BatchState &state,
                                 const GPUInstancedModelBatchComponent &batch,
                                 uint32_t count,
                                 const math::Matrix4f *matrices,
                                 scene::GraphicsContext *graphics,
                                 InstanceRenderPipeline *pipeline,
                                 const ObserverLodContext &lod_ctx,
                                 ValueArray<math::Matrix4f> *out_model_matrices,
                                 ValueArray<math::Vector4f> *out_model_colors,
                                 bool &out_shadow_unsupported);

        ManagedArray<BatchState> states_;
        uint64_t demand_producer_domain_ = 0u;
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
        void OnBuild(RenderPipelineBase *pipeline) override;
    };
}
