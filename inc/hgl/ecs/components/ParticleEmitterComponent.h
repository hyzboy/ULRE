#pragma once

#include <hgl/ecs/core/entity/ComponentRow.h>
#include <hgl/scene/particle/ParticleStageContract.h>
#include <hgl/type/String.h>
#include <cmath>
#include <cstdint>

namespace hgl::ecs
{
    /// 单次世界 Tick 允许的最大固定步数；超过部分保留在累积时间中，下一 Tick 继续追赶。
    inline constexpr uint32_t kParticleEmitterMaxSubsteps = 16u;

    enum class ParticleEmitterStatus : uint8_t
    {
        Pending = 0,
        Running,
        Paused,
        Disabled,
        InvalidConfig,
        Failed
    };

    /// 正式粒子发射器的纯 CPU 描述行。修订、状态归组件；GPU 模拟器与管线槽归系统。
    /// 本行不持有 Vulkan 对象或裸指针（仅继承 ComponentRow 的宿主元数据）。
    struct ParticleEmitterComponent : public ComponentRow
    {
        uint32_t capacity = 64u;
        uint32_t seed = 0u;
        uint32_t burst = 0u;
        float rate = 0.0f;
        float fixed_dt = 1.0f / 30.0f;
        uint32_t max_substeps = 4u;

        float spawn_position[3] = { 0.0f, 0.0f, 0.0f };
        float spawn_spread = 1.0f;
        float spawn_velocity[3] = { 0.0f, 0.0f, 0.0f };
        float spawn_velocity_spread = 1.0f;

        scene::particle::ParticleModulePlan module_plan;

        bool enabled = true;
        bool paused = false;

        uint32_t requested_revision = 1u;
        uint32_t published_revision = 0u;
        uint32_t published_capacity = 0u;
        uint32_t published_step_id = 0u;
        ParticleEmitterStatus status = ParticleEmitterStatus::Pending;
        AnsiString status_reason;

        void MarkDirty()
        {
            ++requested_revision;
            if (status != ParticleEmitterStatus::Disabled)
                status = ParticleEmitterStatus::Pending;
            status_reason.Clear();
        }

        void SetCapacity(const uint32_t value)
        {
            if (capacity != value) { capacity = value; MarkDirty(); }
        }
        void SetSeed(const uint32_t value)
        {
            if (seed != value) { seed = value; MarkDirty(); }
        }
        void SetBurst(const uint32_t value)
        {
            if (burst != value) { burst = value; MarkDirty(); }
        }
        void SetRate(const float value)
        {
            if (rate != value) { rate = value; MarkDirty(); }
        }
        void SetFixedDt(const float value)
        {
            if (fixed_dt != value) { fixed_dt = value; MarkDirty(); }
        }
        void SetMaxSubsteps(const uint32_t value)
        {
            if (max_substeps != value) { max_substeps = value; MarkDirty(); }
        }
        void SetSpawnPosition(const float x, const float y, const float z)
        {
            if (spawn_position[0] != x || spawn_position[1] != y || spawn_position[2] != z)
            {
                spawn_position[0] = x;
                spawn_position[1] = y;
                spawn_position[2] = z;
                MarkDirty();
            }
        }
        void SetSpawnSpread(const float value)
        {
            if (spawn_spread != value) { spawn_spread = value; MarkDirty(); }
        }
        void SetSpawnVelocity(const float x, const float y, const float z)
        {
            if (spawn_velocity[0] != x || spawn_velocity[1] != y || spawn_velocity[2] != z)
            {
                spawn_velocity[0] = x;
                spawn_velocity[1] = y;
                spawn_velocity[2] = z;
                MarkDirty();
            }
        }
        void SetSpawnVelocitySpread(const float value)
        {
            if (spawn_velocity_spread != value) { spawn_velocity_spread = value; MarkDirty(); }
        }
        void SetModulePlan(const scene::particle::ParticleModulePlan &plan)
        {
            module_plan = plan;
            MarkDirty();
        }
        void SetEnabled(const bool value)
        {
            if (enabled != value) { enabled = value; MarkDirty(); }
        }
        void SetPaused(const bool value)
        {
            if (paused != value) { paused = value; MarkDirty(); }
        }
    };

    template<> struct ComponentTypeOf<ParticleEmitterComponent>
    {
        static constexpr ComponentType value = ComponentType::ParticleEmitter;
    };

    inline bool ValidateParticleEmitterConfig(const ParticleEmitterComponent &component,
                                              const char **out_reason = nullptr) noexcept
    {
        const auto fail = [out_reason](const char *reason) noexcept
        {
            if (out_reason)
                *out_reason = reason;
            return false;
        };

        if (component.capacity == 0u)
            return fail("capacity_zero");
        if (!std::isfinite(component.rate) || component.rate < 0.0f)
            return fail("rate_invalid");
        if (!std::isfinite(component.fixed_dt) || component.fixed_dt <= 0.0f
         || component.fixed_dt > 0.25f)
            return fail("fixed_dt_invalid");
        if (component.max_substeps == 0u
         || component.max_substeps > kParticleEmitterMaxSubsteps)
            return fail("max_substeps_invalid");
        if (!std::isfinite(component.spawn_spread) || component.spawn_spread < 0.0f
         || !std::isfinite(component.spawn_velocity_spread)
         || component.spawn_velocity_spread < 0.0f)
            return fail("spawn_spread_invalid");
        for (uint32_t i = 0u; i < 3u; ++i)
            if (!std::isfinite(component.spawn_position[i])
             || !std::isfinite(component.spawn_velocity[i]))
                return fail("spawn_vector_invalid");

        const scene::particle::ParticleModuleValidation validation =
            scene::particle::ValidateParticleModulePlan(component.module_plan);
        if (!validation.valid)
            return fail(validation.reason ? validation.reason : "module_plan_invalid");

        if (out_reason)
            *out_reason = nullptr;
        return true;
    }
}//namespace hgl::ecs
