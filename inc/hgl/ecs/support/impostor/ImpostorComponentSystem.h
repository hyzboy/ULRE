#pragma once

#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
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
        /// 释放全部绑定；组件保留为 Idle，可之后再次 Refresh。
        void Clear();
        uint32_t GetBindingCount() const;
        ImpostorBillboardBatch *GetBatch(const EntityID entity) const;
        /// 同一资产的实体共享一个 loader/snapshot/batch 组。
        uint32_t GetSharedAssetGroupCount() const { return static_cast<uint32_t>(groups_.GetCount()); }

    private:
        struct AssetGroup
        {
            AnsiString uri;
            SharedPtr<scene::impostor::ImpostorAssetLoader> loader;
            SharedPtr<scene::impostor::ImpostorSnapshot> snapshot;
            SharedPtr<ImpostorBillboardBatch> batch;
            uint32_t capacity = 0u;
            uint32_t next_slot = 0u;
            ValueArray<uint32_t> free_slots;
        };
        struct Binding
        {
            /// 组件行挂载身份：同实体同类型替换、卸载或销毁后立即失效，不跨帧保存行指针。
            ComponentRow::Identity identity;
            AnsiString uri;
            AssetGroup *group = nullptr;
            uint32_t instance = UINT32_MAX;
            bool active = false;
        };

        ImpostorComponent *ResolveComponent(const ComponentRow::Identity &identity) const;
        AssetGroup *FindGroup(const AnsiString &uri) const;
        AssetGroup *EnsureGroup(const AnsiString &uri);
        void RemoveEmptyGroups();
        bool EnsureBatchCapacity(AssetGroup &group, uint32_t needed);
        void ReleaseBindingSlot(Binding &binding);

        ECSContext *world_ = nullptr;
        scene::GraphicsContext *graphics_ = nullptr;
        InstanceRenderPipeline *pipeline_ = nullptr;
        ManagedArray<AssetGroup> groups_;
        ManagedArray<Binding> bindings_;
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
