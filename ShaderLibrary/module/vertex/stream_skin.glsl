// @ulre begin
// @ulre name stream_skin
// @ulre kind Utility
// @ulre priority 0
// @ulre end
// Phase 3：GPU 蒙皮（线性混合蒙皮 LBS）。
//
// 输入流由 MeshDrawParams.addr_skin_joints / addr_skin_weights 携带（BDA）：
//   joints  = 每顶点 4 个 uint16 关节下标（uvec2 打包，8 B/顶点）
//   weights = 每顶点 4 个 float 权重（vec4，16 B/顶点）
// 调色板行区间起点由逐实例 bone_offset_out 表按 gl_InstanceIndex 给出，
// 矩阵数据来自 GlobalAddresses.addr_bone_matrix_pool（64 B/矩阵，列主序）。
//
// 任一地址为 0 或该实例 bone_palette_offset == 0 ⇒ 保持静态路径不变。
#ifndef S1_SKIN_GLSL
#define S1_SKIN_GLSL

#define S1_STREAM_SKIN 1

layout(buffer_reference, scalar, buffer_reference_align=4) readonly buffer BoneOffsetOutRef
{
    uint values[];
};

layout(buffer_reference, scalar, buffer_reference_align=16) readonly buffer BoneMatrixRef
{
    mat4 mats[];
};

void ApplySkinningRef(inout vec3 position, inout vec3 normal)
{
    if (draw_params.addr_skin_joints == uint64_t(0)
        || draw_params.addr_skin_weights == uint64_t(0))
        return;

    if (pc_root.addr_world_addresses == uint64_t(0)
        || global_addresses.addr_bone_matrix_pool == uint64_t(0))
        return;

    const uint64_t bone_offsets_addr = world_addresses.addr_bone_offset_out;
    if (bone_offsets_addr == uint64_t(0))
        return;

    const uint palette_offset = BoneOffsetOutRef(bone_offsets_addr).values[gl_InstanceIndex];
    if (palette_offset == 0u)
        return;

    const uint vertex_index = draw_params.vertex_base + VertexIndexID;
    const uvec2 packed_joints = VertexSkinJointsRef(draw_params.addr_skin_joints).data[vertex_index];
    const vec4 weights = VertexSkinWeightsRef(draw_params.addr_skin_weights).data[vertex_index];

    const uint j0 = packed_joints.x & 0xFFFFu;
    const uint j1 = packed_joints.x >> 16u;
    const uint j2 = packed_joints.y & 0xFFFFu;
    const uint j3 = packed_joints.y >> 16u;

    BoneMatrixRef palette = BoneMatrixRef(global_addresses.addr_bone_matrix_pool);
    const mat4 skin =
        palette.mats[palette_offset + j0] * weights.x
      + palette.mats[palette_offset + j1] * weights.y
      + palette.mats[palette_offset + j2] * weights.z
      + palette.mats[palette_offset + j3] * weights.w;

    position = (skin * vec4(position, 1.0)).xyz;
    const vec3 skinned_normal = mat3(skin) * normal;
    const float normal_len = length(skinned_normal);
    if (normal_len > 0.00001)
        normal = skinned_normal / normal_len;
}

#endif // S1_SKIN_GLSL
