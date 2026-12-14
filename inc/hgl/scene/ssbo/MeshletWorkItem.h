#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/graph/contracts/BufferAnnotation.h>
#include <cstddef>
#include <cstdint>

namespace hgl::scene::ssbo
{
    // One row per meshlet-bearing part instance, keyed for dispatch by instance_row.
    // entity_index links diagnostics back to the stable EntityGPU slot; the
    // descriptor range is contiguous and chunked by Task workgroups.
    struct alignas(16) HGL_SSBO_ROW MeshletWorkItem
    {
        uint32_t instance_row = 0;
        uint32_t part_row = 0;          // 0 for standalone geometry
        uint32_t geometry_id = 0;
        uint32_t meshlet_first = 0;    // absolute MeshletDescriptorPool row
        uint32_t meshlet_count = 0;    // descriptor count for this part instance
        uint32_t material_variant = 0; // 0 inherits the Part material
        uint32_t meshlet_flags = 0;    // reserved future format/visibility override bits
        uint32_t entity_index = 0;      // EntityGPU row, used to resolve stable generation in diagnostic shaders
    };

    static_assert(sizeof(MeshletWorkItem) == 32);
    static_assert(alignof(MeshletWorkItem) == 16);
    static_assert(offsetof(MeshletWorkItem, meshlet_first) == 12);
    static_assert(offsetof(MeshletWorkItem, meshlet_count) == 16);
    static_assert(offsetof(MeshletWorkItem, material_variant) == 20);
    static_assert(offsetof(MeshletWorkItem, meshlet_flags) == 24);
    static_assert(offsetof(MeshletWorkItem, entity_index) == 28);
}
