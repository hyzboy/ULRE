#include<hgl/scene/particle/ParticleSimulation.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cmath>

namespace hgl::scene::particle
{
    namespace
    {
        inline bool IsValidCPUStep(const float dt)
        {
            return std::isfinite(dt) && dt > 0.0f && dt <= 0.25f;
        }

        inline void ApplyUpdateModulesCPU(ParticleState &s,
                                          const ParticleModulePlan &plan,
                                          const float dt)
        {
            glm::vec3 velocity(s.velocity[0], s.velocity[1], s.velocity[2]);
            glm::vec3 position(s.position[0], s.position[1], s.position[2]);
            glm::vec3 angular(s.angular_velocity[0], s.angular_velocity[1], s.angular_velocity[2]);

            for (uint32_t i = 0u; i < plan.GetCount(); ++i)
            {
                const ParticleModuleDesc &m = plan.modules.GetData()[i];
                if (m.stage != ParticleModuleStage::ParticleUpdate)
                    continue;

                if (m.kind == ParticleModuleKind::Gravity)
                {
                    velocity.x += m.params[0] * dt;
                    velocity.y += m.params[1] * dt;
                    velocity.z += m.params[2] * dt;
                }
                else if (m.kind == ParticleModuleKind::Wind)
                {
                    velocity.x += m.params[0] * dt;
                    velocity.y += m.params[1] * dt;
                    velocity.z += m.params[2] * dt;
                }
                else if (m.kind == ParticleModuleKind::Drag)
                {
                    const float factor = glm::max(0.0f, 1.0f - m.params[0] * dt);
                    velocity *= factor;
                }
                else if (m.kind == ParticleModuleKind::PointAttractor)
                {
                    const glm::vec3 center(m.params[0], m.params[1], m.params[2]);
                    const float strength = m.params[3];
                    const float radius = m.params[4];
                    const glm::vec3 delta = center - position;
                    const float dist2 = glm::dot(delta, delta);
                    if (dist2 > 1e-8f)
                    {
                        const float dist = std::sqrt(dist2);
                        if (!(radius > 0.0f) || dist < radius)
                        {
                            const float falloff = (radius > 0.0f) ? (1.0f - dist / radius) : 1.0f;
                            velocity += (delta / dist) * (strength * falloff * dt);
                        }
                    }
                }
                else if (m.kind == ParticleModuleKind::Vortex)
                {
                    glm::vec3 axis(m.params[5], m.params[6], m.params[7]);
                    const float alen = glm::length(axis);
                    if (!(alen > 1e-6f))
                        axis = glm::vec3(0.0f, 0.0f, 1.0f);
                    else
                        axis /= alen;

                    const glm::vec3 center(m.params[0], m.params[1], m.params[2]);
                    const float strength = m.params[3];
                    const float radius = m.params[4];
                    const glm::vec3 rvec = position - center;
                    const glm::vec3 radial = rvec - axis * glm::dot(rvec, axis);
                    const float rlen = glm::length(radial);
                    if (rlen > 1e-5f && (!(radius > 0.0f) || rlen < radius))
                    {
                        const glm::vec3 tangent = glm::normalize(glm::cross(axis, radial));
                        const float falloff = (radius > 0.0f) ? (1.0f - rlen / radius) : 1.0f;
                        velocity += tangent * (strength * falloff * dt);
                    }
                }
                else if (m.kind == ParticleModuleKind::CurlNoise)
                {
                    const float k = (m.params[0] > 0.0f) ? m.params[0] : 1.0f;
                    const float amp = m.params[1];
                    const glm::vec3 p = position * k + glm::vec3(m.params[2]);
                    const glm::vec3 curl(
                        -std::sin(p.x) * std::sin(p.y) - std::cos(p.z) * std::cos(p.x),
                        -std::sin(p.y) * std::sin(p.z) - std::cos(p.x) * std::cos(p.y),
                        -std::sin(p.z) * std::sin(p.x) - std::cos(p.y) * std::cos(p.z));
                    velocity += curl * (amp * k * dt);
                }
                else if (m.kind == ParticleModuleKind::VelocityClamp)
                {
                    const float max_speed = m.params[0];
                    const float min_speed = m.params[1];
                    const float speed = glm::length(velocity);
                    if (speed > 1e-8f)
                    {
                        if (max_speed > 0.0f && speed > max_speed)
                            velocity *= max_speed / speed;
                        else if (min_speed > 0.0f && speed < min_speed)
                            velocity *= min_speed / speed;
                    }
                    else if (min_speed > 0.0f)
                    {
                        velocity = glm::vec3(0.0f, 0.0f, min_speed);
                    }
                }
                else if (m.kind == ParticleModuleKind::AgeCurves)
                {
                    const float t = (s.lifetime > 0.0f)
                        ? glm::clamp(s.age / s.lifetime, 0.0f, 1.0f) : 1.0f;
                    if (m.params[0] > 0.0f && m.params[1] > 0.0f)
                    {
                        s.pixel_size[0] = m.params[0] + (m.params[2] - m.params[0]) * t;
                        s.pixel_size[1] = m.params[1] + (m.params[3] - m.params[1]) * t;
                    }
                    if (m.params[4] > 0.0f || m.params[5] > 0.0f)
                    {
                        s.color[3] = m.params[4] + (m.params[5] - m.params[4]) * t;
                    }
                    const uint32_t layer_count = (m.params[7] >= 1.0f)
                        ? static_cast<uint32_t>(m.params[7]) : 0u;
                    if (layer_count > 0u)
                    {
                        uint32_t layer_offset = static_cast<uint32_t>(t * static_cast<float>(layer_count));
                        if (layer_offset >= layer_count)
                            layer_offset = layer_count - 1u;
                        s.texture_layer = static_cast<uint32_t>(m.params[6]) + layer_offset;
                    }
                }
                else if (m.kind == ParticleModuleKind::IntegrateMotion)
                {
                    position += velocity * dt;

                    const float wlen = glm::length(angular);
                    if (wlen > 1e-6f && std::isfinite(wlen))
                    {
                        const float half = wlen * dt * 0.5f;
                        const float sn = std::sin(half) / wlen;
                        const float cw = std::cos(half);
                        const float dx = angular.x * sn;
                        const float dy = angular.y * sn;
                        const float dz = angular.z * sn;
                        // q_new = dq * q (world-space angular velocity), preserving existing rotation.
                        const glm::quat q(s.rotation[3], s.rotation[0], s.rotation[1], s.rotation[2]);
                        const glm::quat dq(cw, dx, dy, dz);
                        const glm::quat out = glm::normalize(dq * q);
                        s.rotation[0] = out.x; s.rotation[1] = out.y;
                        s.rotation[2] = out.z; s.rotation[3] = out.w;
                    }
                }
            }

            s.velocity[0] = velocity.x; s.velocity[1] = velocity.y; s.velocity[2] = velocity.z;
            s.position[0] = position.x; s.position[1] = position.y; s.position[2] = position.z;
            s.angular_velocity[0] = angular.x;
            s.angular_velocity[1] = angular.y;
            s.angular_velocity[2] = angular.z;
        }
    }

    bool ParticleSimulationCPU::Initialize(const uint32_t capacity)
    {
        capacity_ = capacity;
        control_ = ParticleSimulationControl{};
        states_.Clear();
        if (capacity == 0u)
            return false;
        states_.Resize(static_cast<int>(capacity));
        for (uint32_t i = 0u; i < capacity; ++i)
            states_[i] = ParticleState{};
        return true;
    }

    bool ParticleSimulationCPU::Step(const float dt, const uint32_t spawn_count,
                                     const uint32_t spawn_step_id, const ParticleModulePlan &plan)
    {
        if (capacity_ == 0u || !IsValidCPUStep(dt))
            return false;
        uint32_t bad_index = UINT32_MAX;
        if (!ValidateComputeParticlePlan(plan, bad_index))
            return false;

        for (uint32_t i = 0u; i < spawn_count; ++i)
        {
            const uint32_t offset = control_.reserved_count++;
            const uint32_t slot = control_.spawn_base + offset;
            if (slot >= capacity_)
            {
                ++control_.overflow_count;
                continue;
            }
            states_[slot] = MakeDefaultSpawnParticle(spawn_step_id, i, capacity_);
            ++control_.active_count;
        }

        const uint32_t old_active = control_.active_count;
        for (uint32_t i = 0u; i < old_active; ++i)
        {
            ParticleState &s = states_[i];
            if ((s.state_flags & static_cast<uint32_t>(ParticleStateFlag::Alive)) == 0u)
                continue;

            s.age += dt;
            ApplyUpdateModulesCPU(s, plan, dt);

            bool invalid = !std::isfinite(s.age);
            for (int k = 0; k < 3; ++k)
                invalid = invalid || !std::isfinite(s.position[k]) || !std::isfinite(s.velocity[k])
                                || !std::isfinite(s.angular_velocity[k]);
            for (int k = 0; k < 4; ++k)
                invalid = invalid || !std::isfinite(s.rotation[k]) || !std::isfinite(s.color[k]);
            invalid = invalid || !std::isfinite(s.pixel_size[0]) || !std::isfinite(s.pixel_size[1]);
            if (invalid)
            {
                ++control_.invalid_count;
                s.state_flags &= ~static_cast<uint32_t>(ParticleStateFlag::Alive);
                s.state_flags |= static_cast<uint32_t>(ParticleStateFlag::DeadPendingRecycle);
            }
            else if (!(s.age < s.lifetime))
            {
                s.state_flags &= ~static_cast<uint32_t>(ParticleStateFlag::Alive);
                s.state_flags |= static_cast<uint32_t>(ParticleStateFlag::DeadPendingRecycle);
            }
            else
            {
                s.state_flags &= ~static_cast<uint32_t>(ParticleStateFlag::JustSpawned);
            }
        }

        uint32_t alive = 0u;
        for (uint32_t i = 0u; i < old_active; ++i)
        {
            const ParticleState &s = states_[i];
            if ((s.state_flags & static_cast<uint32_t>(ParticleStateFlag::Alive)) != 0u)
            {
                if (alive != i)
                    states_[alive] = s;
                ++alive;
            }
        }

        control_.dead_count = old_active - alive;
        control_.active_count = alive;
        control_.last_alive_count = alive;
        control_.spawn_base = alive;
        control_.reserved_count = 0u;
        return true;
    }
}
