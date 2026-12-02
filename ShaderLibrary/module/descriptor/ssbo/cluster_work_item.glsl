// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterWorkItem.h → ClusterWorkItem
//   布局：kind=ssbo bda=1 access=readwrite size=48 align=16 ref_align=16
//   说明：每个「实例 × part」一行的 cut 工作项（48B）：cluster_first/cluster_count 指向 ClusterMetaPool 连续段，descriptor_first 指向 ClusterDescriptorPool 同位段（Selected 行 = descriptor_first + cluster_index），group_first/count 指向 ClusterGroupPool，view_error_scale 为定点误差预算。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_WORK_ITEM_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_WORK_ITEM_GLSL

struct ClusterWorkItemData
{
    uint instance_row;
    uint part_row;
    uint geometry_id;
    uint cluster_first;
    uint cluster_count;
    uint material_variant;
    uint flags;
    uint entity_index;
    uint group_first;
    uint group_count;
    uint view_error_scale;
    uint descriptor_first;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterWorkItemBufferRef
{
    ClusterWorkItemData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_WORK_ITEM_GLSL
