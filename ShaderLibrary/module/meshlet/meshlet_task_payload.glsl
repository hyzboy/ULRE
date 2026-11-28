#ifndef HGL_SHADERLIB_MODULE_MESHLET_MESHLET_TASK_PAYLOAD_GLSL
#define HGL_SHADERLIB_MODULE_MESHLET_MESHLET_TASK_PAYLOAD_GLSL

#include "contract/engine_constants.glsl"

struct MeshletTaskPayload
{
    uint base_work_item_id;
    uint survivor_count;
    uint material_override_mask;
    uint survivor_meshlet_indices[MESHLET_TASK_MAX_SURVIVORS];
    uint material_variants[MESHLET_TASK_MAX_SURVIVORS];
    uint meshlet_flags[MESHLET_TASK_MAX_SURVIVORS];
};

#endif // HGL_SHADERLIB_MODULE_MESHLET_MESHLET_TASK_PAYLOAD_GLSL
