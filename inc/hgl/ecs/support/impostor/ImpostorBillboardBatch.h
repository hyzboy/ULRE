#pragma once

#include<hgl/ecs/support/instance/InstanceRenderPipeline.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/scene/impostor/ImpostorBillboard.h>
#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/Smart.h>
#include<hgl/type/String.h>

#include<glm/glm.hpp>

namespace hgl::render::vulkan
{
    class Buffer;
}

namespace hgl::scene
{
    class GraphicsContext;
}

namespace hgl::ecs
{
    /// 把 ImpostorSnapshot 的 ShadedColor 纹理数组接入 InstanceRenderPipeline
    /// 的世界尺寸 Billboard 批次。每帧渲染某个观察相机前调用 UpdateForCamera，
    /// 逐实例按实际相机选择图层并更新朝向、尺寸与 UV 映射。
    class ImpostorBillboardBatch final
    {
    public:
        struct InstanceState
        {
            glm::mat4 model_to_world{ 1.0f };
            scene::impostor::ImpostorOutsidePolicy outside_policy =
                scene::impostor::ImpostorOutsidePolicy::FallbackToModel;
            scene::impostor::ImpostorBillboardQuad quad;
            scene::impostor::ImpostorStatusReason reason =
                scene::impostor::ImpostorStatusReason::None;
            bool fallback_to_model = true;
        };

    public:
        ImpostorBillboardBatch(scene::GraphicsContext *graphics,
                               InstanceRenderPipeline *pipeline,
                               SharedPtr<scene::impostor::ImpostorSnapshot> snapshot,
                               const char *debug_name = "ImpostorBillboard",
                               uint32_t capacity = 16u);
        ~ImpostorBillboardBatch();

        ImpostorBillboardBatch(const ImpostorBillboardBatch &) = delete;
        ImpostorBillboardBatch &operator=(const ImpostorBillboardBatch &) = delete;

        bool IsValid() const;
        uint32_t GetBatchIndex() const;
        /// Read-only shadow presentation state of a pipeline batch owned by this adapter.
        bool IsPipelineBatchCastShadow(uint32_t batch_index) const;
        bool IsPipelineBatchImpostorShadow(uint32_t batch_index) const;
        bool IsPipelineBatchShadowProjectionOnly(uint32_t batch_index) const;
        SharedPtr<scene::impostor::ImpostorSnapshot> GetSnapshot() const { return snapshot_; }
        scene::impostor::ImpostorStatusReason GetLastReason() const { return last_reason_; }

        uint32_t AddInstance(const glm::mat4 &model_to_world,
                             scene::impostor::ImpostorOutsidePolicy policy =
                                 scene::impostor::ImpostorOutsidePolicy::FallbackToModel);
        bool SetInstanceTransform(uint32_t index, const glm::mat4 &model_to_world);
        bool SetInstancePolicy(uint32_t index, scene::impostor::ImpostorOutsidePolicy policy);
        /// 控制该实例是否输出可见 Billboard 行（默认启用）。禁用时保留原有相机/策略状态，
        /// 下次启用或相机更新即可恢复；用于 LOD 在模型与 Impostor 之间切换。
        bool SetInstanceEnabled(uint32_t index, bool enabled);
        bool IsInstanceEnabled(uint32_t index) const;
        /// Per-instance Impostor coverage weight for LOD dither crossfade (0..1,
        /// default 1). Values below 1 switch the batch to AlphaDither; the caller
        /// must provide complementary weight 1-alpha on the model side.
        bool SetInstanceCrossfadeAlpha(uint32_t index, float alpha);
        float GetInstanceCrossfadeAlpha(uint32_t index) const;
        bool UpdateForCamera(const scene::impostor::ImpostorBillboardCamera &camera);

        /// 为另一个观察相机建立独立行数据的视图槽（独立 InstanceRenderPipeline 批次，
        /// 共享同一快照纹理）。新视图默认不启用，使用 BindView 切换当前绘制视图。
        /// 失败返回 UINT32_MAX，旧视图保持不变。
        uint32_t CreateView(const scene::impostor::ImpostorBillboardCamera &camera,
                            const char *debug_name = nullptr);
        bool UpdateView(uint32_t view_index,
                        const scene::impostor::ImpostorBillboardCamera &camera);
        bool BindView(uint32_t view_index);
        uint32_t GetBoundView() const { return bound_view_; }
        uint32_t GetViewCount() const { return static_cast<uint32_t>(views_.GetCount()); }
        const InstanceState *GetViewInstanceState(uint32_t view_index,
                                                  uint32_t instance_index) const;

        /// 原子替换已绑定的快照：新快照校验与资源绑定全部成功后才替换，
        /// 旧快照/句柄保持有效直到 GPU 静默退休；已保存相机的视图会立即重算。
        /// 失败返回 false，旧快照与已绑定资源保持不变。
        bool SetSnapshot(SharedPtr<scene::impostor::ImpostorSnapshot> snapshot,
                         scene::impostor::ImpostorStatusReason *out_reason = nullptr);

        void SetEnabled(bool enabled);
        /// World-size Impostor batches can explicitly project their ShadedColor
        /// coverage through the ordinary shadow program. Default is off.
        /// Enabling creates a dedicated shadow-only pipeline batch whose rows are
        /// built from the light direction via UpdateShadowForCamera; the colour
        /// view rows built from the main camera are never reused for shadows.
        bool SetCastShadow(bool enabled);
        bool GetCastShadow() const;
        /// Select whether an instance contributes to the light-direction shadow view.
        bool SetInstanceShadowEnabled(uint32_t index, bool enabled);
        bool IsInstanceShadowEnabled(uint32_t index) const;
        /// Per-cascade light-direction shadow slots (0..3). Each cascade owns its
        /// own shadow-only pipeline batch/rows/indirect commands so one cascade's
        /// selection cannot overwrite another cascade's in-flight shadow data.
        static constexpr uint32_t kShadowSlotCount = 4u;
        bool UpdateShadowForCamera(uint32_t shadow_slot,
                                   const scene::impostor::ImpostorBillboardCamera &light_camera);
        bool SetActiveShadowSlot(uint32_t shadow_slot);
        uint32_t GetActiveShadowSlot() const { return active_shadow_slot_; }
        /// Rebuild the shadow-only rows for a light/cascade camera direction.
        /// Instances whose light-direction view is missing hide their shadow row and
        /// expose fallback_to_model in GetShadowInstanceState(); no stale row remains.
        bool UpdateShadowForCamera(const scene::impostor::ImpostorBillboardCamera &light_camera);
        const InstanceState *GetShadowInstanceState(uint32_t shadow_slot, uint32_t index) const;
        const InstanceState *GetShadowInstanceState(uint32_t index) const;
        uint32_t GetShadowBatchIndex(uint32_t shadow_slot) const;
        uint32_t GetShadowBatchIndex() const;
        bool SetShadowViewEnabled(uint32_t shadow_slot, bool enabled);
        void SetShadowViewEnabled(bool enabled);
        void SetMissingViewPolicy(scene::impostor::ImpostorMissingViewPolicy policy,
                                  float max_angle_deg = 35.0f);

        uint32_t GetInstanceCount() const { return static_cast<uint32_t>(instances_.GetCount()); }
        const InstanceState *GetInstanceState(uint32_t index) const;

    private:
        struct InstanceDesc
        {
            glm::mat4 model_to_world{ 1.0f };
            scene::impostor::ImpostorOutsidePolicy outside_policy =
                scene::impostor::ImpostorOutsidePolicy::FallbackToModel;
            bool enabled = true;
            float crossfade_alpha = 1.0f;
            bool shadow_enabled = false;
        };

        struct ViewSlot
        {
            uint32_t batch_index = UINT32_MAX;
            scene::impostor::ImpostorBillboardCamera camera;
            bool has_camera = false;
            bool enabled = true;
        };

        struct SnapshotResourceSet
        {
            TextureHandle shaded{};
            TextureHandle channels[5]{};
            BufferHandle meta_handle{};
            uint64_t meta_addr = 0u;
            bool pbr = false;
        };

        struct ShadowSlot
        {
            ViewSlot view;
            ValueArray<InstanceState> states;
        };

        bool AcquireSnapshotResources(const SharedPtr<scene::impostor::ImpostorSnapshot> &snapshot,
                                      SnapshotResourceSet &out,
                                      scene::impostor::ImpostorStatusReason *out_reason);
        bool ApplyResourceSetToBatch(uint32_t batch_index, const SnapshotResourceSet &resources);
        void RetireResourceSet(SnapshotResourceSet &resources);
        void ResetViewRows(uint32_t view_index);
        bool UpdateViewInternal(uint32_t view_index,
                                const scene::impostor::ImpostorBillboardCamera &camera);
        bool RefreshCoverageMode();
        bool EnsureShadowView(uint32_t shadow_slot);
        bool BindShadowResources(uint32_t shadow_slot, const SnapshotResourceSet &resources);
        void DestroyShadowView();
        void ReleaseResources();

        scene::GraphicsContext *graphics_ = nullptr;
        InstanceRenderPipeline *pipeline_ = nullptr;
        SharedPtr<scene::impostor::ImpostorSnapshot> snapshot_;
        SnapshotResourceSet resources_;
        uint32_t capacity_ = 0u;
        uint32_t bound_view_ = 0u;
        bool enabled_ = true;
        scene::impostor::ImpostorMissingViewPolicy missing_policy_ =
            scene::impostor::ImpostorMissingViewPolicy::FallbackToModel;
        float missing_max_angle_deg_ = 35.0f;
        scene::impostor::ImpostorStatusReason last_reason_ =
            scene::impostor::ImpostorStatusReason::None;
        ValueArray<InstanceDesc> instances_;
        ValueArray<ViewSlot> views_;
        ShadowSlot shadow_slots_[kShadowSlotCount];
        bool cast_shadow_ = false;
        uint32_t active_shadow_slot_ = 0u;
        AnsiString debug_name_;
        // 布局：[view_index * capacity_ + instance_index]
        ValueArray<InstanceState> view_states_;
    };

    /// 从一组 ECS 实体（如 Prefab 组合体或静态姿态实体）收集静态 Impostor 捕获代理。
    bool CollectImpostorCaptureProxies(ECSContext *world,
                                       const EntityID *entities,
                                       uint32_t entity_count,
                                       ManagedArray<scene::impostor::ImpostorCaptureProxy> &out_proxies);
}
