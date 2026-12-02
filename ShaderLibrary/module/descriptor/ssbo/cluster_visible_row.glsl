// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterSelectionRows.h → ClusterVisibleRow
//   布局：kind=ssbo bda=1 access=readwrite size=16 align=16 ref_align=16
//   说明：pass 可见性测试后的压紧输出（16B）：与 Selected 前四字段同构，独立命名以便阶段 D 追加 pass 列。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_VISIBLE_ROW_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_VISIBLE_ROW_GLSL

struct ClusterVisibleData
{
    uint instance_row;
    uint part_row;
    uint cluster_index;
    uint descriptor_row;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterVisibleBufferRef
{
    ClusterVisibleData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_VISIBLE_ROW_GLSL
