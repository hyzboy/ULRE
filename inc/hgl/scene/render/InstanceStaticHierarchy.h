#pragma once

#include<hgl/scene/render/InstanceVisibilityContract.h>
#include<hgl/type/ValueArray.h>
#include<glm/glm.hpp>
#include<cstdint>

namespace hgl::scene::render
{
    /// Static CPU acceleration hierarchy over one instance batch. It never owns
    /// instance rows or changes their identities; leaves store source indices.
    class InstanceStaticHierarchy
    {
    public:
        struct Node
        {
            InstanceWorldBounds bounds;
            uint32_t left = 0u;
            uint32_t right = 0u;
            uint32_t first = 0u;
            uint32_t count = 0u;
            uint32_t subtree_count = 0u;
            bool leaf = true;
        };

        static constexpr uint32_t kLeafCapacity = 4u;

    private:
        ValueArray<Node> nodes_;
        ValueArray<uint32_t> indices_;
        ValueArray<InstanceWorldBounds> item_bounds_;
        uint32_t item_count_ = 0u;
        bool built_ = false;

        static void SortRange(ValueArray<uint32_t> &indices,
                              const ValueArray<InstanceWorldBounds> &bounds,
                              int lo, int hi, int axis) noexcept
        {
            if (hi - lo < 2)
                return;
            // Median-of-three partition with a small explicit insertion guard.
            auto centroid = [&bounds, axis](uint32_t id) {
                return bounds[id].min[axis] + bounds[id].max[axis];
            };
            const int mid = lo + (hi - lo) / 2;
            if (centroid(indices[mid]) < centroid(indices[lo])) {
                const uint32_t t = indices[lo]; indices[lo] = indices[mid]; indices[mid] = t;
            }
            if (centroid(indices[hi]) < centroid(indices[lo])) {
                const uint32_t t = indices[lo]; indices[lo] = indices[hi]; indices[hi] = t;
            }
            if (centroid(indices[mid]) < centroid(indices[hi])) {
                const uint32_t t = indices[mid]; indices[mid] = indices[hi]; indices[hi] = t;
            }
            const uint32_t pivot_id = indices[hi];
            const float pivot = centroid(pivot_id);
            int i = lo;
            for (int j = lo; j < hi; ++j)
            {
                if (centroid(indices[j]) <= pivot)
                {
                    uint32_t t = indices[i]; indices[i] = indices[j]; indices[j] = t;
                    ++i;
                }
            }
            uint32_t t = indices[i]; indices[i] = indices[hi]; indices[hi] = t;
            SortRange(indices, bounds, lo, i - 1, axis);
            SortRange(indices, bounds, i + 1, hi, axis);
        }

        uint32_t BuildNode(const int lo, const int hi) noexcept
        {
            const int node_index = nodes_.Add(Node{});
            if (node_index < 0)
                return UINT32_MAX;

            InstanceWorldBounds aggregate = item_bounds_[indices_[lo]];
            for (int i = lo + 1; i < hi; ++i)
            {
                const InstanceWorldBounds &b = item_bounds_[indices_[i]];
                aggregate.min.x = b.min.x < aggregate.min.x ? b.min.x : aggregate.min.x;
                aggregate.min.y = b.min.y < aggregate.min.y ? b.min.y : aggregate.min.y;
                aggregate.min.z = b.min.z < aggregate.min.z ? b.min.z : aggregate.min.z;
                aggregate.max.x = b.max.x > aggregate.max.x ? b.max.x : aggregate.max.x;
                aggregate.max.y = b.max.y > aggregate.max.y ? b.max.y : aggregate.max.y;
                aggregate.max.z = b.max.z > aggregate.max.z ? b.max.z : aggregate.max.z;
            }
            Node leaf_node;
            leaf_node.bounds = aggregate;
            leaf_node.leaf = true;
            leaf_node.first = static_cast<uint32_t>(lo);
            leaf_node.count = static_cast<uint32_t>(hi - lo);
            leaf_node.subtree_count = static_cast<uint32_t>(hi - lo);
            nodes_[node_index] = leaf_node;
            if (leaf_node.count <= kLeafCapacity)
                return static_cast<uint32_t>(node_index);

            glm::vec3 centroid_min = item_bounds_[indices_[lo]].min + item_bounds_[indices_[lo]].max;
            glm::vec3 centroid_max = centroid_min;
            for (int i = lo + 1; i < hi; ++i)
            {
                const InstanceWorldBounds &b = item_bounds_[indices_[i]];
                const glm::vec3 c = b.min + b.max;
                centroid_min.x = c.x < centroid_min.x ? c.x : centroid_min.x;
                centroid_min.y = c.y < centroid_min.y ? c.y : centroid_min.y;
                centroid_min.z = c.z < centroid_min.z ? c.z : centroid_min.z;
                centroid_max.x = c.x > centroid_max.x ? c.x : centroid_max.x;
                centroid_max.y = c.y > centroid_max.y ? c.y : centroid_max.y;
                centroid_max.z = c.z > centroid_max.z ? c.z : centroid_max.z;
            }
            const glm::vec3 spread = centroid_max - centroid_min;
            const int axis = (spread.x >= spread.y && spread.x >= spread.z)
                           ? 0 : (spread.y >= spread.z ? 1 : 2);
            SortRange(indices_, item_bounds_, lo, hi - 1, axis);
            const int mid = lo + (hi - lo) / 2;
            const uint32_t left = BuildNode(lo, mid);
            const uint32_t right = BuildNode(mid, hi);
            if (left == UINT32_MAX || right == UINT32_MAX)
            {
                nodes_.Clear();
                return UINT32_MAX;
            }
            Node branch;
            branch.bounds = aggregate;
            branch.leaf = false;
            branch.left = left;
            branch.right = right;
            branch.subtree_count = static_cast<uint32_t>(hi - lo);
            nodes_[node_index] = branch;
            return static_cast<uint32_t>(node_index);
        }

    public:
        void Clear()
        {
            nodes_.Clear();
            indices_.Clear();
            item_bounds_.Clear();
            item_count_ = 0u;
            built_ = false;
        }

        bool Build(const ssbo::InstanceTransformRow *rows,
                   const uint32_t count,
                   const glm::vec3 &local_min,
                   const glm::vec3 &local_max)
        {
            built_ = false;
            item_count_ = 0u;
            nodes_.Clear();
            indices_.Clear();
            item_bounds_.Clear();
            if (!rows || count == 0u)
                return false;

            item_count_ = count;
            for (uint32_t i = 0u; i < count; ++i)
            {
                const InstanceWorldBounds b = ComputeWorldBounds(local_min, local_max, rows[i]);
                if (!b.valid)
                    return false;
                if (item_bounds_.Add(b) < 0 || indices_.Add(i) < 0)
                    return false;
            }
            if (BuildNode(0, static_cast<int>(count)) == UINT32_MAX)
                return false;
            built_ = nodes_.GetCount() > 0;
            return built_;
        }

        bool IsBuilt() const { return built_; }
        uint32_t GetItemCount() const { return item_count_; }
        const ValueArray<Node> &GetNodes() const { return nodes_; }
        const ValueArray<uint32_t> &GetIndices() const { return indices_; }
        const ValueArray<InstanceWorldBounds> &GetItemBounds() const { return item_bounds_; }
    };
}//namespace hgl::scene::render
