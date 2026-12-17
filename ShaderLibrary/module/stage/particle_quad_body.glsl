// GPU 粒子直连主体（ParticleQuad，1 粒子/工作组，4 线程各输出一个 quad 顶点）。
//
// 输入为紧凑后的 ParticleState（state A）与 GPU 生成的间接命令 {groups_x=1, alive, 1}：
//   · gl_WorkGroupID.y 即粒子序号，不使用 gl_DrawID；
//   · 朝向/屏幕固定像素尺寸复用实例变换数学：速度方向对齐 + FixedPixelSize；
//   · 颜色直接取 ParticleState.color（含 alpha，由材质输出；首版不做透明排序）；
//   · 纹理层字段保留在 ABI 中，首版不绑定纹理数组、不采样纹理。
//
// 前置：stage_common_head/stage_common、stream_particle_quad、generated/common_options、
//       interstage_varying 已包含；拓扑提供 WriteParticleVertexOutputs。

#include "module/vertex/helpers/instance_transform_helpers.glsl"

void main()
{
    const uint li = gl_LocalInvocationIndex;
    SetMeshOutputsEXT(4u, 2u);

    const uint particle_index = gl_WorkGroupID.y;
    const ParticleStateData ps = sbo_particle_state.instances[particle_index];

    InstanceTransformData inst;
    inst.position[0] = ps.position[0];
    inst.position[1] = ps.position[1];
    inst.position[2] = ps.position[2];
    inst._pad_pos = 0.0;
    inst.rotation[0] = ps.velocity[0];
    inst.rotation[1] = ps.velocity[1];
    inst.rotation[2] = ps.velocity[2];
    inst.rotation[3] = 1.0;
    inst.scale[0] = 1.0;
    inst.scale[1] = 1.0;
    inst.scale[2] = 1.0;
    inst._pad_scale = 0.0;
    inst.pixel_size[0] = ps.pixel_size[0];
    inst.pixel_size[1] = ps.pixel_size[1];
    inst.texture_layer = ps.texture_layer;
    inst.flags = 0u;

    vec3 local_pos;
    if (li == 0u)
        local_pos = vec3(-1.0, 0.0, -1.0);
    else if (li == 1u)
        local_pos = vec3(-1.0, 0.0,  1.0);
    else if (li == 2u)
        local_pos = vec3( 1.0, 0.0, -1.0);
    else
        local_pos = vec3( 1.0, 0.0,  1.0);

    const bool orthographic = camera.projection[3][3] > 0.5;
    const mat3 basis = InstanceVelocityBasis(inst, InstancePosition(inst),
                                             camera.pos, camera.camera_facing_up,
                                             camera.camera_facing_right,
                                             camera.view_line, camera.view_line,
                                             orthographic);
    const vec2 reference_extent = vec2(1.0, 1.0);
    gl_MeshVerticesEXT[li].gl_Position =
        InstanceFixedPixelClipPos(vec4(local_pos, 1.0), inst, basis, reference_extent,
                                  camera.vp, camera.projection,
                                  vec2(viewport.viewport_resolution));

    WriteParticleVertexOutputs(li, vec4(ps.color[0], ps.color[1], ps.color[2], ps.color[3]));

    if (li == 0u)
    {
        gl_PrimitiveTriangleIndicesEXT[0] = uvec3(0u, 1u, 2u);
        gl_PrimitiveTriangleIndicesEXT[1] = uvec3(2u, 1u, 3u);
    }
}
