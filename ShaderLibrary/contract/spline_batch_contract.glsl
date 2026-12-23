// spline_batch_contract.glsl — frozen new Spline batch ABI (sc-sabi).
// Mirror of inc/hgl/scene/ssbo/SplineBatchRows.h and SplineRows.h.
// The batch address points at SplineBatchHeader; instance rows begin at +32.
// Instance lookup: gl_InstanceIndex - first_instance; L2W index lookup: gl_InstanceIndex.
#ifndef HGL_SPLINE_BATCH_CONTRACT_GLSL
#define HGL_SPLINE_BATCH_CONTRACT_GLSL

#define HGL_SPLINE_BATCH_VERSION 1u
#define HGL_SPLINE_BATCH_HEADER_BYTES 32u
#define HGL_SPLINE_BATCH_HEADER_ALIGN 16u
#define HGL_SPLINE_BATCH_INSTANCE_BYTES 80u
#define HGL_SPLINE_BATCH_INSTANCE_ALIGN 16u
#define HGL_SPLINE_BATCH_INSTANCE_TABLE_OFFSET 32u
#define HGL_SPLINE_BATCH_MAX_INSTANCES 65535u
#define HGL_SPLINE_CURVE_POOL_CAPACITY 4097u
#define HGL_SPLINE_CURVE_USABLE_ROWS 4096u
#define HGL_SPLINE_SECTION_POOL_CAPACITY 262145u
#define HGL_SPLINE_SECTION_USABLE_ROWS 262144u
#define HGL_SPLINE_MAX_SECTIONS_PER_CURVE 100000u

struct SplineBatchHeader
{
    uint version;
    uint flags;
    uint forward_axis;
    uint instance_count;
    float local_axis_min;
    float local_axis_max;
    float range_start;
    float range_end;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineBatchHeaderRef
{
    SplineBatchHeader h;
};

struct SplineBatchInstanceRow
{
    uint curve_row;
    uint flags;
    uint reserved0;
    uint reserved1;
    mat4 local_to_batch;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineBatchInstanceTableRef
{
    SplineBatchInstanceRow rows[];
};

// Existing dual-pool rows (production pools remain 16 B / 128 B with row 0 sentinel).
struct SplineCurveRow
{
    uint section_offset;
    uint section_count;
    uint flags;
    uint reserved;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineCurveRowRef
{
    SplineCurveRow rows[];
};

struct SplineSectionRow
{
    vec3 start_position;
    vec3 end_position;
    vec3 start_tangent;
    vec3 end_tangent;
    vec3 start_normal;
    vec3 end_normal;
    vec3 start_binormal;
    vec3 end_binormal;
    vec3 start_scale;
    vec3 end_scale;
    float start_width;
    float end_width;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineSectionRowRef
{
    SplineSectionRow rows[];
};

// Batch-local instance index for the instance table (no second offset).
uint SplineBatchInstanceIndex(uint global_instance_index, uint first_instance)
{
    return global_instance_index - first_instance;
}

// The L2W index table is addressed by absolute gl_InstanceIndex, never local.
uint SplineBatchL2WIndex(uint global_instance_index)
{
    return global_instance_index;
}

#endif // HGL_SPLINE_BATCH_CONTRACT_GLSL
