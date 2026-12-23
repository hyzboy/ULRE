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
    float spawn_position[3];
    float spawn_spread;
    float spawn_velocity[3];
    float spawn_velocity_spread;
    uint spawn_seed;
    uint _spawn_pad;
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

uint ParticleHash(uint id, uint salt, uint seed)
{
    uint h = id * 747796405u + 2891336453u + salt * 374761393u + seed * 2654435761u;
    h = ((h >> ((h >> 28u) + 4u)) ^ h) * 277803737u;
    h = (h >> 22u) ^ h;
    return h;
}

float ParticleRand(uint id, uint salt, uint seed)
{
    return float(ParticleHash(id, salt, seed) & 0x00FFFFFFu) * (1.0 / 16777216.0);
}

ParticleState MakeSpawnParticle(uint step_id, uint spawn_index, uint cap)
{
    ParticleState s;
    uint id = step_id * cap + spawn_index + 1u;
    uint seed = pc.spawn_seed;
    s.stable_id = id;
    s.seed = ParticleRand(id, 9u, seed);

    s.position[0] = (ParticleRand(id, 0u, seed) - 0.5) * 4.0 * pc.spawn_spread + pc.spawn_position[0];
    s.position[1] = (ParticleRand(id, 1u, seed) - 0.5) * 4.0 * pc.spawn_spread + pc.spawn_position[1];
    s.position[2] = 1.0 + ParticleRand(id, 2u, seed) * 2.0 * pc.spawn_spread + pc.spawn_position[2];
    s._pad_position = 0.0;

    s.velocity[0] = (ParticleRand(id, 3u, seed) - 0.5) * 1.5 * pc.spawn_velocity_spread + pc.spawn_velocity[0];
    s.velocity[1] = (ParticleRand(id, 4u, seed) - 0.5) * 1.5 * pc.spawn_velocity_spread + pc.spawn_velocity[1];
    s.velocity[2] = 0.25 + ParticleRand(id, 5u, seed) * 1.5 * pc.spawn_velocity_spread + pc.spawn_velocity[2];

    s.age = 0.0;
    s.lifetime = 2.0 + ParticleRand(id, 6u, seed) * 3.0;
    s.angular_velocity[0] = (ParticleRand(id, 13u, seed) - 0.5) * 0.5;
    s.angular_velocity[1] = (ParticleRand(id, 14u, seed) - 0.5) * 0.5;
    s.angular_velocity[2] = (ParticleRand(id, 15u, seed) - 0.5) * 2.0;

    s.rotation[0] = 0.0; s.rotation[1] = 0.0;
    s.rotation[2] = 0.0; s.rotation[3] = 1.0;

    s.pixel_size[0] = 16.0 + ParticleRand(id, 7u, seed) * 24.0;
    s.pixel_size[1] = 16.0 + ParticleRand(id, 8u, seed) * 24.0;
    s.texture_layer = id % 4u;
    s.state_flags = 3u; // Alive | JustSpawned

    s.color[0] = 0.35 + ParticleRand(id, 10u, seed) * 0.65;
    s.color[1] = 0.35 + ParticleRand(id, 11u, seed) * 0.65;
    s.color[2] = 0.35 + ParticleRand(id, 12u, seed) * 0.65;
    s.color[3] = 1.0;

    for (int i = 0; i < 6; ++i)
        s._reserved[i] = 0u;
    return s;
}

void main()
{
    if (gl_GlobalInvocationID.x != 0u)
        return;

    ParticleControlRef ctl = ParticleControlRef(pc.control_addr);
    ParticleStateRef states = ParticleStateRef(pc.state_a_addr);
    for (uint spawn_index = 0u; spawn_index < pc.spawn_count; ++spawn_index)
    {
        uint offset = ctl.reserved_count++;
        uint slot = ctl.spawn_base + offset;
        if (slot >= pc.capacity)
        {
            ctl.overflow_count++;
            continue;
        }
        states.instances[slot] = MakeSpawnParticle(pc.spawn_step_id, spawn_index, pc.capacity);
        ctl.active_count++;
    }
}
