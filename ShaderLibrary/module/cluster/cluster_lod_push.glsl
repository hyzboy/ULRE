#ifndef HGL_CLUSTER_LOD_PUSH_GLSL
#define HGL_CLUSTER_LOD_PUSH_GLSL

#include "module/descriptor/ubo/scene_ubo.glsl"
#include "module/descriptor/ssbo/model_expansion_arena.glsl"
#include "module/descriptor/ssbo/meshlet_work_item.glsl"
#include "module/descriptor/ssbo/cluster_geometry_base_row.glsl"
#include "module/cluster/cluster_lod_selection.glsl"

layout(push_constant) uniform ClusterLodPush
{
    uint64_t world;
    uint64_t global;
    uint64_t scratch;
    uint64_t work_items;
    uint64_t draw_commands;
    uint64_t indirect;
    uint64_t batch_info;
    uint64_t l2w_indices;
    uint camera_row;
    uint batch_count;
    uint command_base;
    uint instance_offset;
    float pixel_threshold;
    uint reserved;
} lod_pc;

#endif
