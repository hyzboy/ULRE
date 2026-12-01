// ShaderLibrary/module/meshlet/decode_meshlet_standard.glsl
//
// Standard meshopt-style Meshlet decode.  This module is deliberately isolated
// so a future DGF decoder can replace it without changing the Mesh Shader ABI.

#ifndef ULRE_DECODE_MESHLET_STANDARD_GLSL
#define ULRE_DECODE_MESHLET_STANDARD_GLSL

#include "contract/engine_constants.glsl"

struct MeshletDecodeResult
{
    uint vertex_offset;
    uint triangle_offset;
    uint vertex_count;
    uint triangle_count;
};

MeshletDecodeResult DecodeMeshletStandard(
    MeshletDescriptorBufferRef descriptor_pool,
    uint descriptor_row)
{
    MeshletDescriptorData descriptor = descriptor_pool.rows[descriptor_row];
    MeshletDecodeResult result;
    result.vertex_offset = descriptor.vertex_offset;
    result.triangle_offset = descriptor.triangle_offset;
    result.vertex_count = descriptor.packed_counts & 255u;
    result.triangle_count = (descriptor.packed_counts >> 8) & 255u;
    return result;
}

bool DecodeMeshlet(
    MeshletDescriptorBufferRef descriptor_pool,
    uint descriptor_row,
    out MeshletDecodeResult result)
{
    const MeshletDescriptorData descriptor = descriptor_pool.rows[descriptor_row];
    const uint geometry_format = (descriptor.packed_counts >> 16) & 255u;
    if (geometry_format != MESHLET_FORMAT_STANDARD)
        return false;

    result = DecodeMeshletStandard(descriptor_pool, descriptor_row);
    return true;
}

#endif // ULRE_DECODE_MESHLET_STANDARD_GLSL
