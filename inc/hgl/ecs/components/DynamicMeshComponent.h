#pragma once

#include <hgl/ecs/core/entity/ComponentRow.h>
#include <hgl/ecs/support/storage/ComponentTypeTable.h>
#include <hgl/scene/render/DynamicMesh.h>
#include <cstdint>

namespace hgl::ecs
{
    /// CPU-only authoring row for triangle meshes whose vertex count, index count or topology may change.
    /// Fixed geometry uses Transform; attribute-only updates use their dedicated component.
    struct DynamicMeshComponent final : public ComponentRow
    {
        scene::DynamicMeshData data;
        bool enabled = true;
        uint64_t requested_revision = 1u;
        uint64_t published_revision = 0u;
        scene::DynamicMeshStatus last_status = scene::DynamicMeshStatus::Ok;

        scene::DynamicMeshStatus Set(const scene::DynamicMeshVertex *vertices,
                                     uint32_t vertex_count,
                                     const uint32_t *indices,
                                     uint32_t index_count)
        {
            const scene::DynamicMeshStatus status = data.Set(vertices, vertex_count, indices, index_count);
            last_status = status;
            if (status == scene::DynamicMeshStatus::Ok)
            {
                ++requested_revision;
                if (requested_revision == 0u)
                    requested_revision = 1u;
            }
            return status;
        }

        scene::DynamicMeshStatus Merge(const scene::DynamicMeshPart *parts, uint32_t part_count)
        {
            const scene::DynamicMeshStatus status = data.Merge(parts, part_count);
            last_status = status;
            if (status == scene::DynamicMeshStatus::Ok)
            {
                ++requested_revision;
                if (requested_revision == 0u)
                    requested_revision = 1u;
            }
            return status;
        }

        scene::DynamicMeshStatus Clear()
        {
            return Set(nullptr, 0u, nullptr, 0u);
        }

        bool IsEmpty() const
        {
            return data.GetVertexCount() == 0u && data.GetIndexCount() == 0u;
        }

        void OnDetach();
    };

    template<> struct ComponentTypeOf<DynamicMeshComponent>
    {
        static constexpr ComponentType value = ComponentType::DynamicMesh;
    };
}
