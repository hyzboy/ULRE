// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/scene/ssbo/DgfBlockRow.h → DgfBlockRow
//   布局：kind=ssbo bda=1 access=readonly size=128 align=128 ref_align=16
//   说明：AMD DGF 128B 固定块行（words[32]）；DGF 模式 1 Cluster = 1 块，块内前 20B 为 DGF 头，余下为顶点/拓扑位流。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_DGF_BLOCK_ROW_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_DGF_BLOCK_ROW_GLSL

struct DgfBlockData
{
    uint words[32];
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer ClusterDgfBlockBufferRef
{
    DgfBlockData rows[];
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_DGF_BLOCK_ROW_GLSL
