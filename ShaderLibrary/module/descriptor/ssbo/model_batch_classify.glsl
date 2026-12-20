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
const uint MODEL_BATCH_DEMAND_MAX_LAYERS = 2048u;
const uint MODEL_BATCH_DEMAND_WORD_COUNT = 64u;
const uint MODEL_BATCH_DEMAND_FLAG_REQUESTED = 1u;

// Wire version 2: the first field is a non-reusable subscription ticket,
// not a source hash. producer_domain separates independent producers.
const uint MODEL_BATCH_DEMAND_WIRE_VERSION = 2u;
const uint MODEL_BATCH_DEMAND_WIRE_VERSION_SHIFT = 16u;

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchDemandPacketRef
{
    uint64_t subscription_ticket;
    uint64_t producer_domain;
    uint64_t topology_generation;
    uint64_t binding_generation;
    uint64_t sequence_generation;
    uint64_t view_identity;
    uint layer_count;
    uint requested_count;
    uint flags;
    uint reserved;
    uint words[64];
};

struct ModelBatchDecisionData
{
    uint state;
    uint reason;
    uint primary_layer;
    uint flags;
    float screen_ratio;
    uint weight_q9;
    uint history_state; // low 2 bits history state, high 30 bits submission version
    uint reserved;
};

// F1 observation intent is independent from color visibility.
const uint MODEL_BATCH_OBSERVATION_INTENT_INVALID = 0u;
const uint MODEL_BATCH_OBSERVATION_INTENT_MODEL = 1u;
const uint MODEL_BATCH_OBSERVATION_INTENT_TRANSITION = 2u;
const uint MODEL_BATCH_OBSERVATION_INTENT_FAR = 3u;
const uint MODEL_BATCH_OBSERVATION_FLAG_VALID = 1u << 0u;
const uint MODEL_BATCH_OBSERVATION_FLAG_VISIBLE = 1u << 1u;

struct ModelBatchObservationData
{
    uint intent;
    uint weight_q9;
    uint flags;
    uint reason;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchObservationWriteRef
{
    ModelBatchObservationData rows[];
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
    uint submission_version;
    uint64_t observation_addr;
};

const uint MODEL_BATCH_DECISION_HISTORY_STATE_MASK = 3u;
const uint MODEL_BATCH_DECISION_VERSION_SHIFT = 2u;

const uint MODEL_BATCH_DESC_FLAG_PRESENT = 1u;
const uint MODEL_BATCH_DESC_FLAG_EXTERNAL = 2u;
const uint MODEL_BATCH_DESC_FLAG_HAS_EXTENSION = 4u;
const uint MODEL_BATCH_EXTENSION_VERSION_MASK = 0xFFFFu;
const uint MODEL_BATCH_EXTENSION_VERSION = 1u;
const uint MODEL_BATCH_EXTENSION_FLAG_VALID = 1u << 16u;
const uint MODEL_BATCH_EXTENSION_FLAG_DRAWABLE = 1u << 17u;
// Mirrors kModelBatchExtensionTableOffsetFromDesc == 7864320.
const uint MODEL_BATCH_EXTENSION_TABLE_OFFSET_FROM_DESC =
    81920u * 32u + 65536u * (64u + 16u);

struct ModelBatchExtensionDescData
{
    uint64_t decision_addr;
    uint max_rows;
    uint version_flags;
    uint64_t reserved;
    uint64_t padding; // matches C++ alignas(16) tail padding (row stride 32 bytes)
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelBatchExtensionRef
{
    ModelBatchExtensionDescData rows[];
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
