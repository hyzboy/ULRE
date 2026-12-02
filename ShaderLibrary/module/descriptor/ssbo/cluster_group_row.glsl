// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterRows.h → ClusterGroupRow
//   布局：kind=ssbo bda=1 access=readwrite size=48 align=16 ref_align=16
//   说明：group 行（48B）：误差球是 cut 判定真源；error_ext.x = 更粗替代的累计误差（terminal = FLT_MAX），member_first/count 指向 ClusterMemberPool。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_GROUP_ROW_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_GROUP_ROW_GLSL

struct ClusterGroupData
{
    vec4 center_radius;
    vec4 error_ext;
    int depth;
    uint member_first;
    uint member_count;
    uint flags;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterGroupBufferRef
{
    ClusterGroupData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_GROUP_ROW_GLSL
