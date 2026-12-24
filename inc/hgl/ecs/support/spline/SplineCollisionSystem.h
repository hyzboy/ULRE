#pragma once

#include<hgl/ecs/components/ModelCollisionProxyComponent.h>
#include<hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include<hgl/ecs/support/spatial/ICollisionProxySink.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ValueArray.h>
#include<cstdint>

namespace hgl::ecs
{
    class ECSCoreContext;
    class System;
    class SplineMeshBakeSystem;

    /// Complete offline collision candidate for one component/local view.
    /// Built away from the live proxy; any clipped hull failure rejects the whole batch.
    struct SplineCollisionCandidate
    {
        bool valid = false;
        SplineMeshStatusReason status_reason = SplineMeshStatusReason::None;
        uint32_t expected_hulls = 0u;
        ValueArray<ModelCollisionBody> bodies;
        ValueArray<math::Vector3f> hulls;
    };

    /// Build the complete clipped local hull batch from immutable local bindings.
    /// Hull centers transform as points and relative corners as vectors by the
    /// binding's independent local transform; the host transform is not applied.
    bool BuildSplineCollisionCandidate(const SplineLocalCacheSnapshot &local_snapshot,
                                       float width_scale,
                                       float thickness_scale,
                                       SplineCollisionCandidate &out_candidate);

    /**
     * 实时 SplineMesh 分段复合碰撞代理同步器。
     *
     * 由世界 Tick 内的 SplineMeshBakeSystem 在烘焙后驱动，只消费
     * SplineMeshComponent / InstancedSplineMeshComponent 的 CPU 烘焙快照，
     * 生成分段定向盒（以 ConvexHull 8 顶点表达）写入目标实体的
     * ModelCollisionProxyComponent，再通知世界内挂接的 ICollisionProxySink。
     * 物理侧不依赖渲染管线或 GPU 版本。
     *
     * 每个代理体带本源标志位，关闭碰撞/卸载时只移除本系统写入的体，
     * 保留同一实体上其它来源的刚体代理。
     */
    class SplineCollisionSystem
    {
    public:
        static constexpr uint32_t kSourceCollisionFlag = 0x80000000u;

        static bool IsSplineOwnedBody(const ModelCollisionBody &body) noexcept
        {
            return (body.collision_flags & kSourceCollisionFlag) != 0u;
        }

        SplineCollisionSystem() = default;
        ~SplineCollisionSystem() = default;

        uint32_t GetTotalSyncedSegments() const { return component_segments_; }
        uint32_t GetSyncedEntityCount() const
        {
            return static_cast<uint32_t>(component_states_.GetCount());
        }

        void Reset();

    private:
        friend class SplineMeshBakeSystem;

        struct SourceState
        {
            uint64_t snapshot_serial = 0u;
            uint64_t component_generation = 0u;
            uint64_t confirmed_revision = 0u;
            uint32_t expected_bodies = 0u;
            bool instanced = false;
            bool enable_collision = true;
            float width_scale = 1.0f;
            float thickness_scale = 1.0f;
        };

        struct SinkRef
        {
            const System *owner = nullptr;
            ICollisionProxySink *sink = nullptr;
        };

        void SyncWorld(ECSCoreContext *world);

        bool SinksEqual(const ValueArray<SinkRef> &sinks) const;
        uint32_t CountOwnedBodies(const ModelCollisionProxyComponent *proxy) const;
        uint32_t RemoveOwnedBodies(ModelCollisionProxyComponent *proxy);

        hgl::UnorderedMap<EntityID, SourceState> component_states_;
        ValueArray<SinkRef> last_sinks_;
        bool force_resync_ = false;
        uint32_t component_segments_ = 0u;
        uint64_t next_collision_revision_ = 1u;
    };
}
