#ifndef HGL_SHADERLIB_MODULE_CULL_CULL_DIAGNOSTIC_RECORD_GLSL
#define HGL_SHADERLIB_MODULE_CULL_CULL_DIAGNOSTIC_RECORD_GLSL

struct CullDiagnosticGPURecordData
{
    uint entity_index;
    uint entity_generation;
    uint template_id;
    uint part_row;
    uint geometry_id;
    uint evaluated_stage_mask;
    uint rejected_stage_mask;
    uint meshlet_row;
    uint hzb_mip;
    uint screen_texel_min_x;
    uint screen_texel_min_y;
    uint screen_texel_max_x;
    uint screen_texel_max_y;
    float nearest_depth;
    float hzb_extreme_depth;
    uint hzb_sampled_and_phase;
};

// 相位打包口径与 C++ `CullDiagnosticContract.h` 一致：
// [0..7] = hzb_sampled，[8..15] = cull_phase（0=Single, 1=Early, 2=Late）。
#define CULL_DIAGNOSTIC_PHASE_SINGLE 0u
#define CULL_DIAGNOSTIC_PHASE_EARLY  1u
#define CULL_DIAGNOSTIC_PHASE_LATE   2u

uint pack_hzb_sampled_phase(const uint sampled, const uint cull_phase)
{
    return (sampled & 0xFFu) | ((cull_phase & 0xFFu) << 8u);
}

uint unpack_cull_phase(const uint packed)
{
    return (packed >> 8u) & 0xFFu;
}

layout(buffer_reference, scalar, buffer_reference_align=16) buffer CullDiagnosticBufferRef
{
    uint count;
    uint overflow;
    uint capacity;
    uint frame_serial;
    CullDiagnosticGPURecordData records[];
};

void record_cull_diagnostic(const uint arena_flags,
                            const CullDiagnosticGPURecordData decision)
{
    if ((arena_flags & MODEL_EXPANSION_FLAG_DIAGNOSTIC_RECORDS) == 0u
        || world_addresses.addr_cull_diagnostic == uint64_t(0)
        || world_addresses.cull_diagnostic_capacity == 0u)
        return;

    CullDiagnosticBufferRef diagnostic_buffer =
        CullDiagnosticBufferRef(world_addresses.addr_cull_diagnostic);
    if (diagnostic_buffer.capacity == 0u)
        diagnostic_buffer.capacity = world_addresses.cull_diagnostic_capacity;
    const uint record_index = atomicAdd(diagnostic_buffer.count, 1u);
    const uint record_capacity =
        min(diagnostic_buffer.capacity, world_addresses.cull_diagnostic_capacity);
    if (record_index >= record_capacity)
    {
        atomicAdd(diagnostic_buffer.overflow, 1u);
        return;
    }

    CullDiagnosticGPURecordData corrupted = decision;
    if ((arena_flags & MODEL_EXPANSION_FLAG_FAULT_WRONG_IDENTITY) != 0u)
        corrupted.entity_index += 1u;
    diagnostic_buffer.records[record_index] = corrupted;
}

#endif
