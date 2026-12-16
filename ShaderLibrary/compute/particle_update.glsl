#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
layout(local_size_x = 64) in;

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

struct ParticleModule {
    uint kind;
    uint stage;
    uint domain;
    uint reads;
    uint writes;
    uint emitter_index;
    float params[8];
    uint _pad0;
    uint _pad1;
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
layout(buffer_reference, std430, buffer_reference_align=16) buffer ParticleModuleRef { ParticleModule modules[]; };

vec4 ParticleQuatMul(vec4 a, vec4 b)
{
    // xyzw quaternion multiplication, matching glm quaternion(a.w,b.w)*quaternion(b.w,b.xyz).
    float aw = a.w, bw = b.w;
    vec3 av = a.xyz;
    vec3 bv = b.xyz;
    return vec4(aw * bv + bw * av + cross(av, bv), aw * bw - dot(av, bv));
}

void main()
{
    uint idx = gl_GlobalInvocationID.x;
    ParticleControlRef ctl = ParticleControlRef(pc.control_addr);
    if (idx >= ctl.active_count)
        return;

    ParticleStateRef src = ParticleStateRef(pc.state_a_addr);
    ParticleStateRef dst = ParticleStateRef(pc.state_b_addr);
    ParticleState s = src.instances[idx];

    if ((s.state_flags & 1u) == 0u)
    {
        dst.instances[idx] = s;
        return;
    }

    s.age += pc.dt;
    vec3 velocity = vec3(s.velocity[0], s.velocity[1], s.velocity[2]);
    vec3 position = vec3(s.position[0], s.position[1], s.position[2]);
    vec3 angular = vec3(s.angular_velocity[0], s.angular_velocity[1], s.angular_velocity[2]);

    ParticleModuleRef modules = ParticleModuleRef(pc.module_addr);
    for (uint m_idx = 0u; m_idx < pc.module_count; ++m_idx)
    {
        ParticleModule m = modules.modules[m_idx];
        if (m.stage != 3u) // ParticleUpdate
            continue;

        if (m.kind == 1u) // Gravity
        {
            velocity.x += m.params[0] * pc.dt;
            velocity.y += m.params[1] * pc.dt;
            velocity.z += m.params[2] * pc.dt;
        }
        else if (m.kind == 2u) // Wind
        {
            velocity.x += m.params[0] * pc.dt;
            velocity.y += m.params[1] * pc.dt;
            velocity.z += m.params[2] * pc.dt;
        }
        else if (m.kind == 4u) // Drag
        {
            float factor = max(0.0, 1.0 - m.params[0] * pc.dt);
            velocity *= factor;
        }
        else if (m.kind == 3u) // PointAttractor / negative strength repels
        {
            vec3 center = vec3(m.params[0], m.params[1], m.params[2]);
            float strength = m.params[3];
            float radius = m.params[4];
            vec3 delta = center - position;
            float dist2 = dot(delta, delta);
            if (dist2 > 1e-8)
            {
                float dist = sqrt(dist2);
                if (!(radius > 0.0) || dist < radius)
                {
                    float falloff = (radius > 0.0) ? (1.0 - dist / radius) : 1.0;
                    velocity += (delta / dist) * (strength * falloff * pc.dt);
                }
            }
        }
        else if (m.kind == 5u) // Vortex
        {
            vec3 axis = vec3(m.params[5], m.params[6], m.params[7]);
            float alen = length(axis);
            if (!(alen > 1e-6))
                axis = vec3(0.0, 0.0, 1.0);
            else
                axis /= alen;

            vec3 center = vec3(m.params[0], m.params[1], m.params[2]);
            float strength = m.params[3];
            float radius = m.params[4];
            vec3 rvec = position - center;
            vec3 radial = rvec - axis * dot(rvec, axis);
            float rlen = length(radial);
            if (rlen > 1e-5 && (!(radius > 0.0) || rlen < radius))
            {
                vec3 tangent = normalize(cross(axis, radial));
                float falloff = (radius > 0.0) ? (1.0 - rlen / radius) : 1.0;
                velocity += tangent * (strength * falloff * pc.dt);
            }
        }
        else if (m.kind == 6u) // CurlNoise (divergence-free analytic field)
        {
            float k = (m.params[0] > 0.0) ? m.params[0] : 1.0;
            float amp = m.params[1];
            vec3 p = position * k + vec3(m.params[2]);
            vec3 curl = vec3(
                -sin(p.x) * sin(p.y) - cos(p.z) * cos(p.x),
                -sin(p.y) * sin(p.z) - cos(p.x) * cos(p.y),
                -sin(p.z) * sin(p.x) - cos(p.y) * cos(p.z));
            velocity += curl * (amp * k * pc.dt);
        }
        else if (m.kind == 7u) // VelocityClamp
        {
            float max_speed = m.params[0];
            float min_speed = m.params[1];
            float speed = length(velocity);
            if (speed > 1e-8)
            {
                if (max_speed > 0.0 && speed > max_speed)
                    velocity *= max_speed / speed;
                else if (min_speed > 0.0 && speed < min_speed)
                    velocity *= min_speed / speed;
            }
            else if (min_speed > 0.0)
            {
                velocity = vec3(0.0, 0.0, min_speed);
            }
        }
        else if (m.kind == 9u) // AgeCurves
        {
            float t = (s.lifetime > 0.0) ? clamp(s.age / s.lifetime, 0.0, 1.0) : 1.0;
            if (m.params[0] > 0.0 && m.params[1] > 0.0)
            {
                s.pixel_size[0] = m.params[0] + (m.params[2] - m.params[0]) * t;
                s.pixel_size[1] = m.params[1] + (m.params[3] - m.params[1]) * t;
            }
            if (m.params[4] > 0.0 || m.params[5] > 0.0)
                s.color[3] = m.params[4] + (m.params[5] - m.params[4]) * t;
            uint layer_count = (m.params[7] >= 1.0) ? uint(m.params[7]) : 0u;
            if (layer_count > 0u)
            {
                uint layer_offset = uint(t * float(layer_count));
                if (layer_offset >= layer_count)
                    layer_offset = layer_count - 1u;
                s.texture_layer = uint(m.params[6]) + layer_offset;
            }
        }
        else if (m.kind == 8u) // IntegrateMotion
        {
            position += velocity * pc.dt;

            float wlen = length(angular);
            if (wlen > 1e-6 && !isnan(wlen) && !isinf(wlen))
            {
                float half_angle = wlen * pc.dt * 0.5;
                float sn = sin(half_angle) / wlen;
                float cw = cos(half_angle);
                vec4 dq = vec4(angular * sn, cw);
                vec4 q = vec4(s.rotation[0], s.rotation[1], s.rotation[2], s.rotation[3]);
                q = normalize(ParticleQuatMul(dq, q));
                s.rotation[0] = q.x; s.rotation[1] = q.y;
                s.rotation[2] = q.z; s.rotation[3] = q.w;
            }
        }
    }

    s.velocity[0] = velocity.x; s.velocity[1] = velocity.y; s.velocity[2] = velocity.z;
    s.position[0] = position.x; s.position[1] = position.y; s.position[2] = position.z;
    s.angular_velocity[0] = angular.x;
    s.angular_velocity[1] = angular.y;
    s.angular_velocity[2] = angular.z;

    bool invalid = isnan(s.age) || isinf(s.age);
    for (int k = 0; k < 3; ++k)
        invalid = invalid || isnan(s.position[k]) || isinf(s.position[k])
                          || isnan(s.velocity[k]) || isinf(s.velocity[k])
                          || isnan(s.angular_velocity[k]) || isinf(s.angular_velocity[k]);
    for (int k = 0; k < 4; ++k)
        invalid = invalid || isnan(s.rotation[k]) || isinf(s.rotation[k])
                          || isnan(s.color[k]) || isinf(s.color[k]);
    invalid = invalid || isnan(s.pixel_size[0]) || isinf(s.pixel_size[0])
                      || isnan(s.pixel_size[1]) || isinf(s.pixel_size[1]);

    if (invalid)
    {
        atomicAdd(ctl.invalid_count, 1u);
        s.state_flags &= ~1u;
        s.state_flags |= 4u;
    }
    else if (!(s.age < s.lifetime))
    {
        s.state_flags &= ~1u;
        s.state_flags |= 4u; // DeadPendingRecycle
    }
    else
    {
        s.state_flags &= ~2u; // clear JustSpawned
    }
    dst.instances[idx] = s;
}
