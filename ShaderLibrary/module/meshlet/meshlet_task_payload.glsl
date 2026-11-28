#ifndef ULRE_MESHLET_TASK_PAYLOAD_GLSL
#define ULRE_MESHLET_TASK_PAYLOAD_GLSL

struct MeshletTaskPayload
{
    uint base_work_item_id;
    uint survivor_meshlet_indices[32];
    uint material_override_mask;
};

#endif // ULRE_MESHLET_TASK_PAYLOAD_GLSL
