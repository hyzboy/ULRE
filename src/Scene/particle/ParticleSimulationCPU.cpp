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

            if (!(s.age < s.lifetime))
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
