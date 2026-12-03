// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/graph/ssbo/ClusterCutParams.h → ClusterCutParams
//   布局：kind=ssbo bda=1 access=readonly size=144 align=16 ref_align=16
//   说明：逐批次只读选择参数；必须在使用它的 GPU 提交完成前保持存活且不可修改。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_CUT_PARAMS_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_CUT_PARAMS_GLSL

struct ClusterCutParamsData
{
    uint64_t addr_work_item;
    uint64_t addr_meta;
    uint64_t addr_group;
    uint64_t addr_descriptor;
    uint64_t addr_selected;
    uint64_t addr_header;
    uint64_t addr_nf;
    uint64_t addr_diag;
    uint64_t addr_l2w;
    uint64_t addr_wi_count;
    uint threshold_bits;
    uint selected_capacity;
    uint mode_flags;
    uint work_item_count;
    uint nf_stride;
    uint near_plane_bits;
    uint eye_x_bits;
    uint eye_y_bits;
    uint eye_z_bits;
    uint view_scale_bits;
    uint l2w_base_row;
    uint l2w_capacity;
    uint forward_x_bits;
    uint forward_y_bits;
    uint forward_z_bits;
    uint reserved;
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer ClusterCutParamsBufferRef
{
    ClusterCutParamsData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_CLUSTER_CUT_PARAMS_GLSL
