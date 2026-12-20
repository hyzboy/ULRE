// Batch classification shared ABI, matching inc/hgl/scene/ubo/ModelExpansionArena.h.
// This module defines layouts only; consumers are added by the GPU classification pass.
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MODEL_BATCH_CLASSIFY_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MODEL_BATCH_CLASSIFY_GLSL

const uint MODEL_BATCH_DECISION_LAYOUT_VERSION = 1u;
const uint MODEL_BATCH_DECISION_MODEL = 0u;
const uint MODEL_BATCH_DECISION_CROSSFADE = 1u;
const uint MODEL_BATCH_DECISION_IMPOSTOR = 2u;
const uint MODEL_BATCH_DECISION_HIDDEN = 3u;
const uint MODEL_BATCH_DECISION_REJECTED = 4u;

const uint MODEL_BATCH_REASON_LAYER_NOT_READY = 5u;
const uint MODEL_BATCH_REASON_UNSUPPORTED_TRANSFORM = 6u;
const uint MODEL_BATCH_REASON_OUTSIDE_DOMAIN = 7u;
const uint MODEL_BATCH_REASON_PROXY_ROW_FAILED = 8u;

// ModelBatchDecision.flags carries the ideal (ready-independent) layer set.
// reserved carries its primary layer; display layers stay in primary_layer/row.
const uint MODEL_BATCH_DECISION_IDEAL_L1_SHIFT = 0u;
const uint MODEL_BATCH_DECISION_IDEAL_L2_SHIFT = 11u;
const uint MODEL_BATCH_DECISION_IDEAL_COUNT_SHIFT = 22u;
const uint MODEL_BATCH_DECISION_IDEAL_LAYER_MASK = 0x7FFu;
const uint MODEL_BATCH_DECISION_IDEAL_COUNT_MASK = 3u;

const uint MODEL_BATCH_LAYOUT_HEADER_BYTES = 48u;

struct ModelBatchDecisionData
{
    uint state;
    uint reason;
    uint primary_layer;
    uint flags;
    float screen_ratio;
    uint weight_q9;
    uint history_state;
    uint reserved;
};

struct ModelBatchClassifyParamsData
{
    uint64_t matrix_addr;
    uint64_t history_addr;
    uint64_t decision_addr;
    uint64_t row_addr;
    uint64_t command_addr;
    uint64_t counter_addr;
    uint64_t ready_bitmap_addr;
    uint64_t view_meta_addr;
    float view_projection[16];
    float bounds_min[4];
    float bounds_max[4];
    float anchor[4];
    uint instance_count;
    uint state_capacity;
    uint layout_view_count;
    uint flags;
    float enter_ratio;
    float exit_ratio;
    float viewport_width;
    float viewport_height;
    uint layout_version;
    float nearest_ready_max_angle_deg;
    uint64_t topology_generation;
    uint64_t view_identity;
    uint64_t history_key;
    uint row_capacity;
    uint segment_offset;
    uint segment_count;
    uint rows_per_segment;
    uint command_groups_x;
    uint reserved1;
    uint64_t history_write_addr;
    float view_position[4];
    float view_forward[4];
    uint view_projection_type;
    uint reserved4;
    uint reserved5;
    uint reserved6;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchDecisionRef
{
    ModelBatchDecisionData rows[];
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchDecisionWriteRef
{
    ModelBatchDecisionData rows[];
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer ModelBatchClassifyParamsRef
{
    ModelBatchClassifyParamsData params;
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer ModelBatchReadyBitmapRef
{
    uint words[];
};

layout(buffer_reference, scalar, buffer_reference_align=4) buffer ModelBatchCounterRef
{
    uint words[];
};

struct ModelBatchLayoutHeaderData
{
    uint distribution;
    uint azimuth_count;
    uint elevation_count;
    uint flags;
    float base_elevation_deg;
    float min_elevation_deg;
    float max_elevation_deg;
    float max_angle_deg;
    float alpha_cutoff;
    uint reserved[3];
};

struct ModelBatchViewMetaData
{
    vec4 right;
    vec4 up;
    vec4 direction;
    vec4 center_half;
    vec4 depth_range;
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer ModelBatchLayoutHeaderRef
{
    ModelBatchLayoutHeaderData header;
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer ModelBatchViewMetaRef
{
    ModelBatchViewMetaData views[];
};

struct ClassifyInstanceRowData
{
    float position[3];
    float pad_pos;
    float rotation[4];
    float scale[3];
    float pad_scale;
    float pixel_size[2];
    uint texture_layer;
    uint flags;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClassifyInstanceRowRef
{
    ClassifyInstanceRowData rows[];
};

struct ModelBatchIndirectCommandData
{
    uint group_count_x;
    uint group_count_y;
    uint group_count_z;
};

layout(buffer_reference, scalar, buffer_reference_align=4) buffer ModelBatchIndirectCommandRef
{
    ModelBatchIndirectCommandData commands[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MODEL_BATCH_CLASSIFY_GLSL
