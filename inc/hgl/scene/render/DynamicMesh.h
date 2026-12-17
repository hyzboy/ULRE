#pragma once

#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/type/ValueArray.h>

#include<cstdint>

namespace hgl::scene
{
    /// 首版动态网格只支持一种固定顶点布局：
    /// Position = VK_FORMAT_R32G32B32_SFLOAT，Color = VK_FORMAT_R32G32B32A32_SFLOAT。
    /// 顶点坐标是该模型的世界坐标；首版不提供独立模型矩阵。
    struct DynamicMeshVertex
    {
        float position[3] = { 0.0f, 0.0f, 0.0f };
        float color[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    };

    enum class DynamicMeshStatus : uint8_t
    {
        Ok = 0,
        NullVertices,
        NullIndices,
        OrphanVertices,
        IndexCountNotTriangleMultiple,
        NonFiniteVertex,
        IndexOutOfRange,
        TooManyElements,
        PartOverflow,
        NotValidated,
    };

    const char *GetDynamicMeshStatusName(const DynamicMeshStatus status) noexcept;

    /// 管线使用的固定顶点布局。CPU 合并与 GPU 发布均以此为准。
    GeometryVertexFormat CreateDynamicMeshVertexFormat();

    /// 一次相对平移：只用于把常规几何从各自局部空间放入统一模型空间。
    struct DynamicMeshPart
    {
        const DynamicMeshVertex *vertices = nullptr;
        uint32_t vertex_count = 0u;
        const uint32_t *indices = nullptr;
        uint32_t index_count = 0u;
        float translation[3] = { 0.0f, 0.0f, 0.0f };
    };

    /**
     * 一个完整的 CPU 动态网格快照。
     *
     * 容量（可写上限）属于 GPU 资源；本类型只描述一次发布的完整有效数据。
     * Set/Merge 校验失败时保持原有数据与版本不变。空网格（0 顶点、0 索引）合法。
     */
    class DynamicMeshData
    {
        ValueArray<DynamicMeshVertex> vertices;
        ValueArray<uint32_t> indices;
        BoundingVolumes bounds;
        uint64_t revision = 0u;

        static DynamicMeshStatus ValidateInput(const DynamicMeshVertex *vertices,
                                                const uint32_t vertex_count,
                                                const uint32_t *indices,
                                                const uint32_t index_count);

        bool Commit(ValueArray<DynamicMeshVertex> &&new_vertices,
                    ValueArray<uint32_t> &&new_indices,
                    const BoundingVolumes &new_bounds);

    public:

        DynamicMeshData() = default;

        const DynamicMeshVertex *GetVertices() const { return vertices.GetData(); }
        const uint32_t *GetIndices() const { return indices.GetData(); }
        uint32_t GetVertexCount() const { return static_cast<uint32_t>(vertices.GetCount()); }
        uint32_t GetIndexCount() const { return static_cast<uint32_t>(indices.GetCount()); }
        const BoundingVolumes &GetBounds() const { return bounds; }
        uint64_t GetRevision() const { return revision; }

        static DynamicMeshStatus Validate(const DynamicMeshVertex *vertices,
                                          const uint32_t vertex_count,
                                          const uint32_t *indices,
                                          const uint32_t index_count);

        /// 发布完整快照。校验失败或分配失败时返回非 Ok，且旧数据与 revision 保持不变。
        DynamicMeshStatus Set(const DynamicMeshVertex *vertices,
                              const uint32_t vertex_count,
                              const uint32_t *indices,
                              const uint32_t index_count);

        /// 将多个同材质、同格式的完整几何合并成一个模型空间快照。
        /// 每个部件的索引在内部加上该部件的输出顶点基址，源索引必须是部件内局部索引。
        /// 任一部分非法或总量溢出时返回错误并保持旧数据不变。
        DynamicMeshStatus Merge(const DynamicMeshPart *parts, const uint32_t part_count);
    };
}
