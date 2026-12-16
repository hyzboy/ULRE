#pragma once

#include<hgl/scene/render/InstanceVisibilityContract.h>
#include<hgl/math/spatial/StaticBVH.h>
#include<hgl/type/ValueArray.h>
#include<cstdint>

namespace hgl::scene::render
{
    /// Instance adapter for the reusable static BVH. It owns only derived bounds
    /// and source indices; instance rows and their identities remain external.
    class InstanceStaticHierarchy
    {
    public:
        using Node = hgl::math::spatial::StaticBVH::Node;

        static constexpr uint32_t kLeafCapacity = 4u;

    private:
        hgl::math::spatial::StaticBVH bvh_;

    public:
        void Clear()
        {
            bvh_.Clear();
        }

        bool Build(const ssbo::InstanceTransformRow *rows,
                   const uint32_t count,
                   const glm::vec3 &local_min,
                   const glm::vec3 &local_max)
        {
            bvh_.Clear();
            if (!rows || count == 0u)
                return false;

            ValueArray<InstanceWorldBounds> bounds;
            for (uint32_t i = 0u; i < count; ++i)
            {
                const InstanceWorldBounds world = ComputeWorldBounds(local_min, local_max, rows[i]);
                if (!world.IsValid() || bounds.Add(world) < 0)
                {
                    bvh_.Clear();
                    return false;
                }
            }

            if (!bvh_.Build(bounds.GetData(), count, kLeafCapacity))
            {
                bvh_.Clear();
                return false;
            }

            return true;
        }

        bool IsBuilt() const { return bvh_.IsBuilt(); }
        uint32_t GetItemCount() const { return bvh_.GetItemCount(); }
        const ValueArray<Node> &GetNodes() const { return bvh_.GetNodes(); }
        const ValueArray<uint32_t> &GetIndices() const { return bvh_.GetIndices(); }
        const ValueArray<InstanceWorldBounds> &GetItemBounds() const { return bvh_.GetItemBounds(); }
    };
}//namespace hgl::scene::render
