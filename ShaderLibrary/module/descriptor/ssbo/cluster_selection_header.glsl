// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterSelectionRows.h → ClusterSelectionHeader
//   布局：kind=ssbo bda=1 access=readwrite size=32 align=16 ref_align=16
//   说明：选择队列头（32B）：selected/visible 的原子追加计数、work_item_count、overflow_flags（非 0 ⇒ 整批作废）与单调 stage（Idle→CutDone→VisibleDone→Ready）。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_SELECTION_HEADER_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_SELECTION_HEADER_GLSL

struct ClusterSelectionHeaderData
{
    uint selected_count;
    uint visible_count;
    uint work_item_count;
    uint overflow_flags;
    uint stage;
    uint reserved0;
    uint reserved1;
    uint reserved2;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterSelectionHeaderBufferRef
{
    ClusterSelectionHeaderData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_SELECTION_HEADER_GLSL
