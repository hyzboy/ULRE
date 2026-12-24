#pragma once

#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
#include<hgl/ecs/support/impostor/ImpostorLod.h>
#include<hgl/ecs/components/ImpostorComponent.h>
#include<hgl/ecs/core/entity/ComponentRow.h>
#include<hgl/ecs/support/pipeline/RenderPipelineSystem.h>
#include<hgl/ecs/render/vulkan/SystemExtension.h>
#include<hgl/scene/impostor/ImpostorAssetLoader.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/Smart.h>

namespace hgl::ecs
{
    class ECSContext;
    class InstanceRenderPipeline;
    struct ImpostorComponent;

    /// Read-only, value-based observation of one Impostor entity/view.
    /// Carries opaque group identities, readiness, selected/blended layers and LOD
    /// presentation values; exposes no batch pointer, internal pointer or snapshot handle.
    struct ImpostorObservation
    {
        EntityID entity{};
        bool mounted = false;
        bool bound = false;
        bool active = false;
        bool enabled = false;
        bool visible = false;
        bool ready = false;
        bool snapshot_valid = false;
        bool batch_valid = false;
        bool draw_billboard = false;
        bool fallback_to_model = true;
        bool view_in_domain = false;
        bool selected_view_ready = false;
        bool blend_views_ready = false;

        uint64_t snapshot_id = 0u;
        uint64_t batch_snapshot_id = 0u;
        uint64_t asset_group_id = 0u;
        uint64_t batch_group_id = 0u;
        uint32_t shared_asset_group_count = 0u;
        uint32_t asset_group_member_count = 0u;
        uint32_t batch_group_member_count = 0u;
        uint32_t batch_instance_count = 0u;

        uint32_t layer_count = 0u;
        uint32_t ready_view_count = 0u;
        uint32_t ready_channel_count = 0u;
        uint32_t required_channel_count = 0u;
        ImpostorSourceKind source_kind = ImpostorSourceKind::Baked;
        scene::impostor::ImpostorAssetLoadState load_state =
            scene::impostor::ImpostorAssetLoadState::Idle;
        scene::impostor::ImpostorStatusReason reason =
            scene::impostor::ImpostorStatusReason::ResourceNotReady;
        scene::impostor::ImpostorOutsidePolicy outside_policy =
            scene::impostor::ImpostorOutsidePolicy::FallbackToModel;
        scene::impostor::ImpostorMissingViewPolicy missing_policy =
            scene::impostor::ImpostorMissingViewPolicy::FallbackToModel;
        float missing_max_angle_deg = 0.0f;

        uint32_t selected_layer = 0u;
        uint32_t blend_count = 0u;
        uint32_t blend_layers[3] = { 0u, 0u, 0u };
        float blend_weights[3] = { 1.0f, 0.0f, 0.0f };
        glm::vec3 world_center{ 0.0f };

        bool lod_enabled = false;
        bool lod_impostor_selected = false;
        bool lod_model_color_visible = true;
        bool lod_model_shadow_visible = true;
        float lod_screen_ratio = 0.0f;
        float lod_crossfade_alpha = 0.0f;
        bool lod_in_hysteresis_band = false;
        bool lod_outside_domain = false;
    };

    /// 自动管理 ImpostorComponent 的加载、资产绑定、实体变换及安全释放。
    /// 主线程更新；GraphicsContext、InstanceRenderPipeline 必须比系统活得久。
    class ImpostorComponentSystem final
    {
    public:
        ImpostorComponentSystem();
        ImpostorComponentSystem(ECSContext *world, scene::GraphicsContext *graphics,
                                InstanceRenderPipeline *pipeline);
        ~ImpostorComponentSystem();

        /// 绑定世界/图形/管线；须在首次 Refresh/Update 前调用。相同目标重复调用为幂等，
        /// 不破坏已有绑定与加载状态；切换目标时须先释放已有绑定。
        void Initialize(ECSContext *world, scene::GraphicsContext *graphics,
                        InstanceRenderPipeline *pipeline);

        ImpostorComponentSystem(const ImpostorComponentSystem &) = delete;
        ImpostorComponentSystem &operator=(const ImpostorComponentSystem &) = delete;

        /// 同步组件集合（新增、换 URI、移除）并推进加载；不驱动渲染，不创建每帧 ECS 实体。
        uint32_t Refresh();
        /// 推进加载并更新所有可见组件；camera 是当前绘制相机。
        uint32_t Update(const scene::impostor::ImpostorBillboardCamera &camera);
        /// 带投影/视口参数的更新：用于按屏幕占比执行关联模型 LOD。
        uint32_t Update(const scene::impostor::ImpostorBillboardCamera &camera,
                        const glm::mat4 &view_projection,
                        uint32_t viewport_width,
                        uint32_t viewport_height);
        /// 释放全部绑定；组件保留为 Idle，可之后再次 Refresh。
        void Clear();
        uint32_t GetBindingCount() const;
        /// Value-only observation by entity; never exposes batch/snapshot/internal pointers.
        ImpostorObservation QueryObservation(EntityID entity) const;
        /// 同一资产的实体共享一个 loader/snapshot/batch 组。
        uint32_t GetSharedAssetGroupCount() const { return static_cast<uint32_t>(groups_.GetCount()); }

    private:
        /// 规范来源键：Baked 为资产 URI；Generated 为完整生成请求来源身份。
        struct SourceKey
        {
            ImpostorSourceKind kind = ImpostorSourceKind::Baked;
            AnsiString uri;
            scene::impostor::ImpostorJobRequest generate;
            uint64_t generate_index_key = 0u;
            uint32_t layer_count = 0u;
            bool full_bake = false;

            bool Matches(const SourceKey &other) const
            {
                if (kind != other.kind)
                    return false;
                if (kind == ImpostorSourceKind::Baked)
                    return uri == other.uri;
                return full_bake == other.full_bake
                    && generate_index_key == other.generate_index_key
                    && scene::impostor::ImpostorJobManager::IsSameSourceRequest(generate, other.generate);
            }
        };
        /// 受管源键：同源共享 loader 或协调器订阅、预算与已发布快照。
        struct AssetGroup
        {
            uint64_t group_id = 0u;
            SourceKey key;
            SharedPtr<scene::impostor::ImpostorAssetLoader> loader;
            SharedPtr<scene::impostor::ImpostorSnapshot> snapshot;
            uint64_t demand_ticket = 0u;
            uint64_t demand_shared_id = 0u;
            bool demand_failed = false;
            scene::impostor::ImpostorStatusReason demand_failure_reason =
                scene::impostor::ImpostorStatusReason::None;
        };
        /// 批级键：资产快照版本 + 材质 + missing 策略与已校验角度；outside_policy 保持逐实例。
        struct BatchGroup
        {
            uint64_t group_id = 0u;
            AssetGroup *asset = nullptr;
            SharedPtr<scene::impostor::ImpostorSnapshot> snapshot;
            scene::impostor::ImpostorMissingViewPolicy missing_policy =
                scene::impostor::ImpostorMissingViewPolicy::FallbackToModel;
            float missing_max_angle_deg = 35.0f;
            SharedPtr<ImpostorBillboardBatch> batch;
            uint32_t capacity = 0u;
            uint32_t next_slot = 0u;
            ValueArray<uint32_t> free_slots;
        };
        struct Binding
        {
            /// 组件行挂载身份：同实体同类型替换、卸载或销毁后立即失效，不跨帧保存行指针。
            ComponentRow::Identity identity;
            SourceKey source;
            bool source_valid = false;
            AssetGroup *asset = nullptr;
            BatchGroup *batch_group = nullptr;
            uint32_t instance = UINT32_MAX;
            bool active = false;
            uint32_t lod_binding = UINT32_MAX;
        };

        ImpostorComponent *ResolveComponent(const ComponentRow::Identity &identity) const;
        bool ResolveSourceKey(const ImpostorComponent &component, SourceKey &out,
                              scene::impostor::ImpostorStatusReason &out_reason) const;
        AssetGroup *FindAssetGroup(const SourceKey &source) const;
        AssetGroup *EnsureAssetGroup(const SourceKey &source);
        BatchGroup *FindBatchGroup(const AssetGroup *asset,
                                   const SharedPtr<scene::impostor::ImpostorSnapshot> &snapshot,
                                   scene::impostor::ImpostorMissingViewPolicy policy,
                                   float max_angle_deg) const;
        BatchGroup *EnsureBatchGroup(AssetGroup *asset,
                                     const SharedPtr<scene::impostor::ImpostorSnapshot> &snapshot,
                                     scene::impostor::ImpostorMissingViewPolicy policy,
                                     float max_angle_deg);
        void RemoveEmptyGroups();
        bool EnsureBatchCapacity(BatchGroup &group, uint32_t needed);
        bool BindSlot(Binding &binding, AssetGroup *asset, BatchGroup &group);
        void ReleaseBindingSlot(Binding &binding);
        void DisableBinding(Binding &binding);
        void RemoveLodBinding(Binding &binding);
        bool SyncLodBinding(Binding &binding, const ImpostorComponent &component, AssetGroup *asset);
        uint32_t UpdateInternal(const scene::impostor::ImpostorBillboardCamera &camera,
                                const glm::mat4 *view_projection,
                                uint32_t viewport_width,
                                uint32_t viewport_height);
        bool EnsureGeneratedSubscription(AssetGroup &group);
        void ReleaseGeneratedSubscription(AssetGroup &group);
        void UpdateGeneratedDemand(AssetGroup &group);
        scene::impostor::ImpostorAssetLoadState GetAssetState(
            const AssetGroup &group, scene::impostor::ImpostorStatusReason &out_reason) const;

        ECSContext *world_ = nullptr;
        scene::GraphicsContext *graphics_ = nullptr;
        InstanceRenderPipeline *pipeline_ = nullptr;
        uint64_t producer_domain_ = 0u;
        uint64_t next_group_id_ = 1u;
        ManagedArray<AssetGroup> groups_;
        ManagedArray<BatchGroup> batch_groups_;
        ManagedArray<Binding> bindings_;
        AutoDelete<ImpostorLodSystem> lod_system_;
    };

    /// 注册在 InstanceBuildSystem 之前的 RenderBatch 系统：每帧自动以当前渲染
    /// 相机刷新 ImpostorComponent 实体，无需应用手写 loader/batch 生命周期。
    class ImpostorComponentBuildSystem final : public BuildSystem, public IVulkanPipelineDependentSystem
    {
    public:
        explicit ImpostorComponentBuildSystem(const AnsiString &name = "ImpostorComponentBuildSystem");
        ImpostorComponentSystem *GetComponentSystem() { return &components_; }
        void ReleasePipelineDependents() override { components_.Clear(); }
    private:
        ImpostorComponentSystem components_;
        RenderPipelineBase *GetPipeline(ECSContext *context) override;
        void OnBuild(RenderPipelineBase *pipeline) override;
    };
}
