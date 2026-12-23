#pragma once

#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/ModelCollisionProxyComponent.h>
#include<hgl/ecs/support/spatial/ICollisionProxySink.h>
#include<hgl/ecs/support/spline/SplineMeshRenderPipeline.h>
#include<hgl/type/String.h>
#include<hgl/type/ValueArray.h>
#include<hgl/type/UnorderedMap.h>
#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;

    struct SplineCollisionBindingDesc
    {
        float width_scale = 1.0f;
        float thickness_scale = 1.0f;
    };

    /**
     * 实时 SplineMesh 分段复合碰撞代理同步器。
     *
     * 从 SplineMeshRenderPipeline 最新已发布的分段帧生成分段定向盒（以 ConvexHull
     * 8 顶点表达，避免欧拉角约定歧义），写入目标实体的 ModelCollisionProxyComponent，
     * 再交由 JoltPhysicsSystem 重建刚体。物理侧只消费与渲染共用的 CPU 分段数据，
     * 不反读 GPU 资源。
     */
    class SplineCollisionSystem
    {
    public:
        struct Binding
        {
            uint32_t mesh_id = 0u;
            Entity *entity = nullptr;
            SplineCollisionBindingDesc desc{};
            uint64_t last_synced_revision = 0u;
            uint32_t segment_count = 0u;
        };

        SplineCollisionSystem() = default;
        ~SplineCollisionSystem() = default;

        bool Bind(uint32_t mesh_id, Entity *entity, const SplineCollisionBindingDesc &desc = SplineCollisionBindingDesc{});
        bool Unbind(uint32_t mesh_id);
        void Clear();

        /// 同步全部绑定的曲线网格（仅 revision 变化时重建碰撞体）。
        uint32_t SyncAll(SplineMeshRenderPipeline *pipeline, ICollisionProxySink *sink = nullptr);
        uint32_t SyncMesh(SplineMeshRenderPipeline *pipeline, uint32_t mesh_id, ICollisionProxySink *sink = nullptr);

        /// 正式组件路径：只消费 CPU 烘焙快照，不依赖渲染管线或 GPU 版本。
        uint32_t SyncComponents(ECSContext *world, ICollisionProxySink *sink = nullptr);
        void ClearComponentState(ECSContext *world, ICollisionProxySink *sink = nullptr);

        uint32_t GetBindingCount() const { return static_cast<uint32_t>(bindings_.GetCount()); }
        uint32_t GetTotalSyncedSegments() const;
        bool GetBinding(uint32_t mesh_id, Binding &out) const;

    private:
        hgl::ValueArray<Binding> bindings_;
        hgl::UnorderedMap<EntityID, uint64_t> component_revisions_;
        uint32_t component_segments_ = 0u;

        bool ClearComponentProxy(Entity *entity, ICollisionProxySink *sink);
    };
}
