#pragma once

#include <hgl/ecs/core/system/System.h>
#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/ecs/support/spline/SplineCollisionSystem.h>
#include <hgl/type/Smart.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    class ECSCoreContext;
    struct SplineMeshComponent;
    struct InstancedSplineMeshComponent;

    class SplineMeshBakeSystem final : public System
    {
    public:
        explicit SplineMeshBakeSystem(const AnsiString &name = "SplineMeshBakeSystem");
        ~SplineMeshBakeSystem() override = default;

        void SetWorld(ECSCoreContext *context) { world_ = context; }
        void Update(float deltaTime) override;
        void Shutdown() override;

        const SplineBakedSnapshot *GetSnapshot(EntityID entity) const;
        const SplineBakedSnapshot *GetInstancedSnapshot(EntityID entity) const;

        /// Bypass world-local immutable local cache (host transform is never part of the bake).
        const SplineLocalCacheSnapshot *GetLocalSnapshot(EntityID entity) const;
        const SplineLocalCacheSnapshot *GetInstancedLocalSnapshot(EntityID entity) const;
        uint64_t GetLocalBakeCount() const { return local_bake_count_; }
        uint32_t GetLocalCacheEntryCount() const { return local_cache_entry_count_; }

        uint64_t GetBakeCount() const { return bake_count_; }
        uint32_t GetCollisionSegmentCount() const { return collision_.GetTotalSyncedSegments(); }

    private:
        struct State
        {
            hgl::SharedPtr<SplineBakedSnapshot> snapshot;
            uint64_t last_attempt_revision = 0u;
            uint64_t seen_transform_version = 0u;
            bool attempted = false;
            bool retry_resources = false;

            hgl::SharedPtr<SplineLocalCacheSnapshot> local_snapshot;
            uint64_t local_last_attempt_revision = 0u;
            bool local_attempted = false;
            bool local_retry_resources = false;
            SplineMeshStatusReason local_last_status = SplineMeshStatusReason::None;
        };

        struct LocalCacheBucket
        {
            SplineLocalCacheKey key{};
            hgl::SharedPtr<SplineLocalCurveSnapshot> snapshot;
            hgl::SharedPtr<LocalCacheBucket> next;
        };

        ECSCoreContext *world_ = nullptr;
        hgl::UnorderedMap<EntityID, hgl::SharedPtr<State>> single_states_;
        hgl::UnorderedMap<EntityID, hgl::SharedPtr<State>> instanced_states_;
        hgl::UnorderedMap<uint64_t, hgl::SharedPtr<LocalCacheBucket>> local_caches_;
        uint64_t next_serial_ = 1u;
        uint64_t next_local_serial_ = 1u;
        uint64_t next_local_view_serial_ = 1u;
        uint64_t bake_count_ = 0u;
        uint64_t local_bake_count_ = 0u;
        uint32_t local_cache_entry_count_ = 0u;
        SplineCollisionSystem collision_;

        bool ResolveSourceBounds(const hgl::PrimitiveHandle &handle,
                                 bool use_explicit_bounds,
                                 const hgl::math::Vector3f &explicit_min,
                                 const hgl::math::Vector3f &explicit_max,
                                 hgl::math::Vector3f &out_min,
                                 hgl::math::Vector3f &out_max) const;

        void UpdateSingle(Entity *entity, SplineMeshComponent *component);
        void UpdateInstanced(Entity *entity, InstancedSplineMeshComponent *component);
        void UpdateSingleLocal(Entity *entity, SplineMeshComponent *component, State &state);
        void UpdateInstancedLocal(Entity *entity, InstancedSplineMeshComponent *component, State &state);
        hgl::SharedPtr<SplineLocalCurveSnapshot> FindOrBakeLocalCurve(
            const SplineMeshComponent &component,
            const hgl::math::Vector3f &source_min,
            const hgl::math::Vector3f &source_max,
            SplineMeshStatusReason &out_reason);

        State *EnsureState(UnorderedMap<EntityID, SharedPtr<State>> &states, EntityID entity);
        void ReapRemoved();
    };
}
