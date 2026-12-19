#pragma once

#include<hgl/ecs/support/impostor/ImpostorBillboardBatch.h>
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
        ImpostorComponentSystem(ECSContext *world, scene::GraphicsContext *graphics,
                                InstanceRenderPipeline *pipeline);
        ~ImpostorComponentSystem();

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

    private:
        struct Binding
        {
            EntityID entity{};
            ImpostorComponent *component = nullptr;
            AnsiString uri;
            SharedPtr<scene::impostor::ImpostorAssetLoader> loader;
            SharedPtr<scene::impostor::ImpostorSnapshot> bound_snapshot;
            SharedPtr<ImpostorBillboardBatch> batch;
            uint32_t instance = UINT32_MAX;
        };
        ECSContext *world_ = nullptr;
        scene::GraphicsContext *graphics_ = nullptr;
        InstanceRenderPipeline *pipeline_ = nullptr;
        ManagedArray<Binding> bindings_;
    };
}
