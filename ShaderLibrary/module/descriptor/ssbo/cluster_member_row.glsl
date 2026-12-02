// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterRows.h → ClusterMemberRow
//   布局：kind=ssbo bda=1 access=readwrite size=4 align=4 ref_align=16
//   说明：裸 u32 cluster 下标行（4B）：group 成员表与叶下标表共用同一行布局。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_MEMBER_ROW_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_MEMBER_ROW_GLSL

struct ClusterMemberData
{
    uint cluster_index;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterMemberBufferRef
{
    ClusterMemberData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_MEMBER_ROW_GLSL
