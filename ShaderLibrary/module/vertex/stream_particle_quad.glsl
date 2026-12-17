// @ulre begin
// @ulre name stream_particle_quad
// @ulre kind Utility
// @ulre priority 0
// @ulre end
// GPU 粒子直连（ParticleQuad）读取的紧凑 ParticleState 布局。
// 真源：inc/hgl/scene/particle/ParticleAttributeContract.h（128B，16B 对齐）。
// 数据基址由 ParticleRenderPipeline 通过 pc_root.addr_l2w 传入（只读，不复用 L2W 语义）。
#ifndef HGL_STREAM_PARTICLE_QUAD_GLSL
#define HGL_STREAM_PARTICLE_QUAD_GLSL

struct ParticleStateData
{
    float position[3];
    float _pad_position;
    float velocity[3];
    float age;
    float rotation[4];
    float angular_velocity[3];
    float lifetime;
    float pixel_size[2];
    uint  texture_layer;
    uint  state_flags;
    float color[4];
    float seed;
    uint  stable_id;
    uint  _reserved[6];
};

layout(buffer_reference, std430, buffer_reference_align=16) buffer ParticleStateRef
{
    ParticleStateData instances[];
};

#define sbo_particle_state ParticleStateRef(pc_root.addr_l2w)

#endif // HGL_STREAM_PARTICLE_QUAD_GLSL
