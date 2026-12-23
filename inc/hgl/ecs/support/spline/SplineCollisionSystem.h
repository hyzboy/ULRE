#pragma once

#include<hgl/ecs/core/entity/Entity.h>
#include<hgl/ecs/components/ModelCollisionProxyComponent.h>
#include<hgl/ecs/support/spatial/ICollisionProxySink.h>
#include<hgl/type/UnorderedMap.h>
#include<cstdint>

namespace hgl::ecs
{
    class ECSContext;

    /**
     * 实时 SplineMesh 分段复合碰撞代理同步器。
     *
     * 只消费 SplineMeshComponent / InstancedSplineMeshComponent 的 CPU 烘焙快照，
     * 生成分段定向盒（以 ConvexHull 8 顶点表达）写入目标实体的
     * ModelCollisionProxyComponent，再交由 JoltPhysicsSystem 重建刚体。
     * 物理侧不依赖渲染管线或 GPU 版本。
     */
    class SplineCollisionSystem
    {
    public:
        SplineCollisionSystem() = default;
        ~SplineCollisionSystem() = default;

        /// 从正式组件的 CPU 烘焙快照同步碰撞代理（仅 revision 变化时重建碰撞体）。
        uint32_t SyncComponents(ECSContext *world, ICollisionProxySink *sink = nullptr);
        void ClearComponentState(ECSContext *world, ICollisionProxySink *sink = nullptr);

        uint32_t GetTotalSyncedSegments() const { return component_segments_; }

    private:
        hgl::UnorderedMap<EntityID, uint64_t> component_revisions_;
        uint32_t component_segments_ = 0u;

        bool ClearComponentProxy(Entity *entity, ICollisionProxySink *sink);
    };
}
