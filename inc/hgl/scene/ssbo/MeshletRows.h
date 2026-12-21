#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/contracts/BufferAnnotation.h>
#include <hgl/math/Vector.h>
#include <hgl/shader/contract/GpuCullContract.h>
#include <cstddef>
#include <cstdint>

namespace hgl::scene::ssbo
{
    using hgl::math::Vector4f;

    struct alignas(16) HGL_SSBO_BDA MeshletDescriptorRow
    {
        uint32_t vertex_offset = 0;
        uint32_t triangle_offset = 0;
        uint32_t bounds_index = 0;
        // low 8: vertex count; next 8: triangle count; bits 16..23: geometry format;
        // bits 24..31: descriptor flags.
        uint32_t packed_counts = 0;
    };

    inline constexpr uint32_t kMeshletGeometryFormatShift = 16u;
    inline constexpr uint32_t kMeshletGeometryFormatMask = 0xFFu;

    inline hgl::shader::contract::MeshletGeometryFormat GetMeshletGeometryFormat(
        const MeshletDescriptorRow &descriptor)
    {
        return static_cast<hgl::shader::contract::MeshletGeometryFormat>(
            (descriptor.packed_counts >> kMeshletGeometryFormatShift)
                & kMeshletGeometryFormatMask);
    }

    inline void SetMeshletGeometryFormat(
        MeshletDescriptorRow &descriptor,
        const hgl::shader::contract::MeshletGeometryFormat format)
    {
        constexpr uint32_t kFormatFieldMask =
            kMeshletGeometryFormatMask << kMeshletGeometryFormatShift;
        descriptor.packed_counts =
            (descriptor.packed_counts & ~kFormatFieldMask)
            | (static_cast<uint32_t>(format) << kMeshletGeometryFormatShift);
    }

    struct alignas(16) HGL_SSBO_BDA MeshletBoundsRow
    {
        Vector4f center_radius = Vector4f(0.0f);
        float cone_apex[3] = { 0.0f, 0.0f, 0.0f };
        uint32_t cone_axis_cutoff_packed = 0;
    };

    struct HGL_SSBO_BDA MeshletVertexRow
    {
        uint32_t vertex_index = 0;
    };

    struct HGL_SSBO_BDA MeshletTriangleRow
    {
        uint32_t packed_indices = 0;
    };

    static_assert(sizeof(MeshletDescriptorRow) == 16);
    static_assert(alignof(MeshletDescriptorRow) == 16);
    static_assert(sizeof(MeshletBoundsRow) == 32);
    static_assert(alignof(MeshletBoundsRow) == 16);
    static_assert(offsetof(MeshletBoundsRow, cone_apex) == 16);
    static_assert(offsetof(MeshletBoundsRow, cone_axis_cutoff_packed) == 28);
    static_assert(sizeof(MeshletVertexRow) == 4);
    static_assert(sizeof(MeshletTriangleRow) == 4);
}
