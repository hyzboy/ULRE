// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/scene/ssbo/ClusterRows.h → ClusterGeometryBaseRow
//   布局：kind=ssbo bda=1 access=readwrite size=48 align=16 ref_align=16
//   说明：一个 Geometry 的 Cluster DAG 六表基址/计数汇总（48B，只读资产侧）。**一号双表**：行号 = geometry_id（与 MeshDrawParams 同 ID 索引，本池从不 Acquire）。地址 GlobalAddresses::addr_cluster_geometry_base_pool。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_GEOMETRY_BASE_ROW_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_GEOMETRY_BASE_ROW_GLSL

struct ClusterGeometryBaseData
{
    uint cluster_first;
    uint cluster_count;
    uint group_first;
    uint group_count;
    uint descriptor_first;
    uint bounds_first;
    uint member_first;
    uint member_count;
    uint vertex_first;
    uint leaf_count;
    uint flags;
    uint triangle_first;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ClusterGeometryBaseBufferRef
{
    ClusterGeometryBaseData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_GEOMETRY_BASE_ROW_GLSL
