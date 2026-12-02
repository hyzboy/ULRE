// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterSelectionRows.h → ClusterSelectedRow
//   布局：kind=ssbo bda=1 access=readwrite size=16 align=16 ref_align=16
//   说明：cut 选中的 cluster（16B）：instance_row/part_row 为来源，cluster_index 是稳定 cluster ID，descriptor_row = descriptor_first + cluster_index。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_SELECTED_ROW_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_SELECTED_ROW_GLSL

struct ClusterSelectedData
{
    uint instance_row;
    uint part_row;
    uint cluster_index;
    uint descriptor_row;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterSelectedBufferRef
{
    ClusterSelectedData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_SELECTED_ROW_GLSL
