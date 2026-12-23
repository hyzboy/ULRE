#pragma once

#include <hgl/ecs/core/system/System.h>
#include <hgl/ecs/support/spline/SplineBakedSnapshot.h>
#include <hgl/type/Smart.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::ecs
{
    class ECSContext;
    struct SplineMeshComponent;
    struct InstancedSplineMeshComponent;

    class SplineMeshBakeSystem final : public System
    {
    public:
        explicit SplineMeshBakeSystem(const AnsiString &name = "SplineMeshBakeSystem");
        ~SplineMeshBakeSystem() override = default;

        void SetWorld(ECSContext *context) { world_ = context; }
        void Update(float deltaTime) override;

        const SplineBakedSnapshot *GetSnapshot(EntityID entity) const;
        const SplineBakedSnapshot *GetInstancedSnapshot(EntityID entity) const;
        uint64_t GetBakeCount() const { return bake_count_; }

    private:
        struct State
        {
            hgl::SharedPtr<SplineBakedSnapshot> snapshot;
            uint64_t last_attempt_revision = 0u;
            uint64_t seen_transform_version = 0u;
            bool attempted = false;
            bool retry_resources = false;
        };

        ECSContext *world_ = nullptr;
        hgl::UnorderedMap<EntityID, hgl::SharedPtr<State>> single_states_;
        hgl::UnorderedMap<EntityID, hgl::SharedPtr<State>> instanced_states_;
        uint64_t next_serial_ = 1u;
        uint64_t bake_count_ = 0u;

        bool ResolveSourceBounds(const hgl::PrimitiveHandle &handle,
                                 hgl::math::Vector3f &out_min,
                                 hgl::math::Vector3f &out_max) const;

        void UpdateSingle(Entity *entity, SplineMeshComponent *component);
        void UpdateInstanced(Entity *entity, InstancedSplineMeshComponent *component);

        State *EnsureState(UnorderedMap<EntityID, SharedPtr<State>> &states, EntityID entity);
        void ReapRemoved();
    };
}
