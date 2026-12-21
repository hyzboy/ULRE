#include<hgl/scene/render/DynamicMesh.h>
#include<hgl/math/geometry/AABB.h>

#include<climits>
#include<cmath>
#include<cstring>
#include<limits>

namespace hgl::scene
{
    namespace
    {
        constexpr uint32_t kMaxDynamicElements = static_cast<uint32_t>(INT_MAX);

        bool IsFinite(float value)
        {
            return std::isfinite(value) != 0;
        }

        bool ComputeBounds(const ValueArray<DynamicMeshVertex> &vertices, BoundingVolumes &out_bounds)
        {
            out_bounds.Clear();

            if(vertices.IsEmpty())
                return true;

            float min_x = std::numeric_limits<float>::max();
            float min_y = std::numeric_limits<float>::max();
            float min_z = std::numeric_limits<float>::max();
            float max_x = std::numeric_limits<float>::lowest();
            float max_y = std::numeric_limits<float>::lowest();
            float max_z = std::numeric_limits<float>::lowest();

            const DynamicMeshVertex *data = vertices.GetData();
            const uint32_t count = static_cast<uint32_t>(vertices.GetCount());

            for(uint32_t i = 0u; i < count; ++i)
            {
                const float x = data[i].position[0];
                const float y = data[i].position[1];
                const float z = data[i].position[2];

                if(x < min_x) min_x = x;
                if(y < min_y) min_y = y;
                if(z < min_z) min_z = z;
                if(x > max_x) max_x = x;
                if(y > max_y) max_y = y;
                if(z > max_z) max_z = z;
            }

            out_bounds.SetFromAABB(math::Vector3f(min_x, min_y, min_z),
                                   math::Vector3f(max_x, max_y, max_z));
            return true;
        }
    }

    const char *GetDynamicMeshStatusName(const DynamicMeshStatus status) noexcept
    {
        switch(status)
        {
            case DynamicMeshStatus::Ok: return "Ok";
            case DynamicMeshStatus::NullVertices: return "NullVertices";
            case DynamicMeshStatus::NullIndices: return "NullIndices";
            case DynamicMeshStatus::OrphanVertices: return "OrphanVertices";
            case DynamicMeshStatus::IndexCountNotTriangleMultiple: return "IndexCountNotTriangleMultiple";
            case DynamicMeshStatus::NonFiniteVertex: return "NonFiniteVertex";
            case DynamicMeshStatus::IndexOutOfRange: return "IndexOutOfRange";
            case DynamicMeshStatus::TooManyElements: return "TooManyElements";
            case DynamicMeshStatus::PartOverflow: return "PartOverflow";
            case DynamicMeshStatus::NotValidated: return "NotValidated";
            default: return "Unknown";
        }
    }

    GeometryVertexFormat CreateDynamicMeshVertexFormat()
    {
        GeometryVertexFormat format;
        format.Add(::hgl::render::VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT, 3u, sizeof(float) * 3u);
        format.Add(::hgl::render::VertexSemantic::Color, VK_FORMAT_R32G32B32A32_SFLOAT, 4u, sizeof(float) * 4u);
        return format;
    }

    DynamicMeshStatus DynamicMeshData::ValidateInput(const DynamicMeshVertex *in_vertices,
                                                     const uint32_t vertex_count,
                                                     const uint32_t *in_indices,
                                                     const uint32_t index_count)
    {
        if(vertex_count > kMaxDynamicElements || index_count > kMaxDynamicElements)
            return DynamicMeshStatus::TooManyElements;

        if(vertex_count == 0u && index_count == 0u)
            return DynamicMeshStatus::Ok;

        if(index_count == 0u)
            return DynamicMeshStatus::OrphanVertices;

        if((index_count % 3u) != 0u)
            return DynamicMeshStatus::IndexCountNotTriangleMultiple;

        if(vertex_count == 0u)
            return DynamicMeshStatus::IndexOutOfRange;

        if(!in_vertices)
            return DynamicMeshStatus::NullVertices;

        if(!in_indices)
            return DynamicMeshStatus::NullIndices;

        for(uint32_t i = 0u; i < vertex_count; ++i)
        {
            const DynamicMeshVertex &v = in_vertices[i];

            if(!IsFinite(v.position[0]) || !IsFinite(v.position[1]) || !IsFinite(v.position[2])
             || !IsFinite(v.color[0]) || !IsFinite(v.color[1])
             || !IsFinite(v.color[2]) || !IsFinite(v.color[3]))
                return DynamicMeshStatus::NonFiniteVertex;
        }

        for(uint32_t i = 0u; i < index_count; ++i)
        {
            if(in_indices[i] >= vertex_count)
                return DynamicMeshStatus::IndexOutOfRange;
        }

        return DynamicMeshStatus::Ok;
    }

    DynamicMeshStatus DynamicMeshData::Validate(const DynamicMeshVertex *in_vertices,
                                                const uint32_t vertex_count,
                                                const uint32_t *in_indices,
                                                const uint32_t index_count)
    {
        return ValidateInput(in_vertices, vertex_count, in_indices, index_count);
    }

    bool DynamicMeshData::Commit(ValueArray<DynamicMeshVertex> &&new_vertices,
                                 ValueArray<uint32_t> &&new_indices,
                                 const BoundingVolumes &new_bounds)
    {
        vertices = new_vertices;
        indices = new_indices;
        bounds = new_bounds;
        ++revision;
        return true;
    }

    DynamicMeshStatus DynamicMeshData::Set(const DynamicMeshVertex *in_vertices,
                                           const uint32_t vertex_count,
                                           const uint32_t *in_indices,
                                           const uint32_t index_count)
    {
        const DynamicMeshStatus status = ValidateInput(in_vertices, vertex_count, in_indices, index_count);

        if(status != DynamicMeshStatus::Ok)
            return status;

        try
        {
            ValueArray<DynamicMeshVertex> new_vertices;
            ValueArray<uint32_t> new_indices;
            BoundingVolumes new_bounds;

            if(vertex_count > 0u)
            {
                new_vertices.Resize(static_cast<int>(vertex_count));
                std::memcpy(new_vertices.GetData(), in_vertices, sizeof(DynamicMeshVertex) * vertex_count);
            }

            if(index_count > 0u)
            {
                new_indices.Resize(static_cast<int>(index_count));
                std::memcpy(new_indices.GetData(), in_indices, sizeof(uint32_t) * index_count);
            }

            ComputeBounds(new_vertices, new_bounds);
            Commit(std::move(new_vertices), std::move(new_indices), new_bounds);
            return DynamicMeshStatus::Ok;
        }
        catch(...)
        {
            return DynamicMeshStatus::TooManyElements;
        }
    }

    DynamicMeshStatus DynamicMeshData::Merge(const DynamicMeshPart *parts, const uint32_t part_count)
    {
        if(part_count == 0u)
        {
            ValueArray<DynamicMeshVertex> empty_vertices;
            ValueArray<uint32_t> empty_indices;
            BoundingVolumes empty_bounds;
            empty_bounds.Clear();
            Commit(std::move(empty_vertices), std::move(empty_indices), empty_bounds);
            return DynamicMeshStatus::Ok;
        }

        if(!parts)
            return DynamicMeshStatus::PartOverflow;

        uint64_t total_vertices = 0u;
        uint64_t total_indices = 0u;

        for(uint32_t p = 0u; p < part_count; ++p)
        {
            const DynamicMeshPart &part = parts[p];
            const DynamicMeshStatus status = ValidateInput(part.vertices, part.vertex_count,
                                                           part.indices, part.index_count);

            if(status != DynamicMeshStatus::Ok)
                return status;

            if(!IsFinite(part.translation[0]) || !IsFinite(part.translation[1]) || !IsFinite(part.translation[2]))
                return DynamicMeshStatus::NonFiniteVertex;

            total_vertices += part.vertex_count;
            total_indices += part.index_count;

            if(total_vertices > kMaxDynamicElements || total_indices > kMaxDynamicElements)
                return DynamicMeshStatus::PartOverflow;

            if(total_vertices > static_cast<uint64_t>(UINT32_MAX))
                return DynamicMeshStatus::PartOverflow;
        }

        try
        {
            ValueArray<DynamicMeshVertex> new_vertices;
            ValueArray<uint32_t> new_indices;
            BoundingVolumes new_bounds;

            if(total_vertices > 0u)
                new_vertices.Resize(static_cast<int>(total_vertices));

            if(total_indices > 0u)
                new_indices.Resize(static_cast<int>(total_indices));

            uint32_t vertex_base = 0u;
            uint32_t index_base = 0u;

            for(uint32_t p = 0u; p < part_count; ++p)
            {
                const DynamicMeshPart &part = parts[p];

                for(uint32_t i = 0u; i < part.vertex_count; ++i)
                {
                    DynamicMeshVertex v = part.vertices[i];
                    v.position[0] += part.translation[0];
                    v.position[1] += part.translation[1];
                    v.position[2] += part.translation[2];

                    if(!IsFinite(v.position[0]) || !IsFinite(v.position[1]) || !IsFinite(v.position[2]))
                        return DynamicMeshStatus::NonFiniteVertex;

                    new_vertices[static_cast<int>(vertex_base + i)] = v;
                }

                for(uint32_t i = 0u; i < part.index_count; ++i)
                {
                    const uint64_t merged_index = static_cast<uint64_t>(vertex_base) + part.indices[i];
                    if(merged_index > UINT32_MAX)
                        return DynamicMeshStatus::PartOverflow;

                    new_indices[static_cast<int>(index_base + i)] = static_cast<uint32_t>(merged_index);
                }

                vertex_base += part.vertex_count;
                index_base += part.index_count;
            }

            ComputeBounds(new_vertices, new_bounds);
            Commit(std::move(new_vertices), std::move(new_indices), new_bounds);
            return DynamicMeshStatus::Ok;
        }
        catch(...)
        {
            return DynamicMeshStatus::PartOverflow;
        }
    }
}
