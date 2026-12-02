// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterRows.h → ClusterMetaRow
//   布局：kind=ssbo bda=1 access=readwrite size=16 align=16 ref_align=16
//   说明：DAG 链接信息（16B）：owner_group、refined_group（0xFFFFFFFF = 叶），depth_flags 低 8 位深度、次 8 位 flags。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_META_ROW_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_META_ROW_GLSL

struct ClusterMetaData
{
    uint owner_group;
    uint refined_group;
    uint depth_flags;
    uint reserved;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterMetaBufferRef
{
    ClusterMetaData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_META_ROW_GLSL
