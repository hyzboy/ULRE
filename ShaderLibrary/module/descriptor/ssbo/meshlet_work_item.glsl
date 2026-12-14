// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/scene/ssbo/MeshletWorkItem.h → MeshletWorkItem
//   布局：kind=ssbo bda=1 access=readwrite size=32 align=16 ref_align=16
//   说明：以 instance_row 为行号的 Part 实例工作项；meshlet_first/count 描述连续 ClusterDescriptorPool 叶前缀行范围。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MESHLET_WORK_ITEM_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MESHLET_WORK_ITEM_GLSL

struct MeshletWorkItemData
{
    uint instance_row;
    uint part_row;
    uint geometry_id;
    uint meshlet_first;
    uint meshlet_count;
    uint material_variant;
    uint meshlet_flags;
    uint entity_index;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer MeshletWorkItemBufferRef
{
    MeshletWorkItemData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MESHLET_WORK_ITEM_GLSL
