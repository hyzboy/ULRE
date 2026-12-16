#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
layout(local_size_x = 1) in;

layout(push_constant) uniform ParticleSimPush {
    uint64_t state_a_addr;
    uint64_t state_b_addr;
    uint64_t control_addr;
    uint64_t indirect_addr;
    uint64_t module_addr;
    uint capacity;
    uint spawn_count;
    uint spawn_step_id;
    uint module_count;
    uint groups_x;
    float dt;
} pc;

struct ParticleState {
    float position[3];
    float _pad_position;
    float velocity[3];
    float age;
    float rotation[4];
    float angular_velocity[3];
    float lifetime;
    float pixel_size[2];
    uint texture_layer;
    uint state_flags;
    float color[4];
    float seed;
    uint stable_id;
    uint _reserved[6];
};

layout(buffer_reference, std430, buffer_reference_align=16) buffer ParticleStateRef { ParticleState instances[]; };
layout(buffer_reference, std430, buffer_reference_align=16) buffer ParticleControlRef {
    uint active_count;
    uint spawn_base;
    uint reserved_count;
    uint overflow_count;
    uint dead_count;
    uint last_alive_count;
    uint invalid_count;
    uint _pad;
};
layout(buffer_reference, std430, buffer_reference_align=16) buffer ParticleIndirectRef { uint args[3]; };

void main()
{
    if (gl_GlobalInvocationID.x != 0u)
        return;

    ParticleStateRef src = ParticleStateRef(pc.state_b_addr);
    ParticleStateRef dst = ParticleStateRef(pc.state_a_addr);
    ParticleControlRef ctl = ParticleControlRef(pc.control_addr);

    uint old_count = ctl.active_count;
    uint alive = 0u;
    for (uint i = 0u; i < old_count; ++i)
    {
        ParticleState s = src.instances[i];
        if ((s.state_flags & 1u) != 0u)
        {
            dst.instances[alive] = s;
            ++alive;
        }
    }

    ctl.dead_count = old_count - alive;
    ctl.active_count = alive;
    ctl.last_alive_count = alive;
    ctl.spawn_base = alive;
    ctl.reserved_count = 0u;

    ParticleIndirectRef indirect = ParticleIndirectRef(pc.indirect_addr);
    indirect.args[0] = pc.groups_x;
    indirect.args[1] = alive;
    indirect.args[2] = 1u;
}
