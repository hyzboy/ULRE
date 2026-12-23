#pragma once

#include <hgl/ecs/components/ParticleEmitterComponent.h>
#include <hgl/type/ValueArray.h>
#include <cmath>
#include <cstdint>

namespace hgl::ecs
{
    struct ParticleEmitterSubstepPlan
    {
        uint32_t spawn_count = 0u;
        uint32_t spawn_step_id = 0u;
    };

    struct ParticleEmitterTickOutput
    {
        uint32_t substep_count = 0u;
        ParticleEmitterSubstepPlan substeps[kParticleEmitterMaxSubsteps]{};
        uint32_t first_step_id = 0u;
        uint32_t total_spawn = 0u;
        double remaining_time = 0.0;
    };

    struct ParticleEmitterScheduleRecord
    {
        ComponentRow::Identity identity{};
        uint32_t next_step_id = 0u;
        uint32_t burst_remaining = 0u;
        uint32_t last_tick_substeps = 0u;
        uint32_t last_tick_spawn = 0u;
        uint64_t ticks = 0u;
        uint64_t total_steps = 0u;
        uint64_t total_spawned = 0u;
        double accumulated_time = 0.0;
        double spawn_fraction = 0.0;
    };

    /// 世界 Tick 驱动的纯 CPU 发射器调度器：按组件身份保存独立累积时间、爆发计数与步号。
    /// 暂停保留累积时间与 GPU 状态；禁用在调度器里停止推进，由管线撤发布并退休 GPU 记录。
    class ParticleEmitterScheduler
    {
        ValueArray<ParticleEmitterScheduleRecord> records_;

    public:
        void Clear() { records_.Clear(); }

        int GetCount() const { return records_.GetCount(); }

        ParticleEmitterScheduleRecord *Find(const ComponentRow::Identity &identity)
        {
            for (int i = 0; i < records_.GetCount(); ++i)
                if (records_[i].identity == identity)
                    return &records_[i];
            return nullptr;
        }

        const ParticleEmitterScheduleRecord *Find(const ComponentRow::Identity &identity) const
        {
            for (int i = 0; i < records_.GetCount(); ++i)
                if (records_[i].identity == identity)
                    return &records_[i];
            return nullptr;
        }

        bool Remove(const ComponentRow::Identity &identity)
        {
            for (int i = 0; i < records_.GetCount(); ++i)
            {
                if (records_[i].identity == identity)
                {
                    records_.Delete(i);
                    return true;
                }
            }
            return false;
        }

        ParticleEmitterScheduleRecord *Ensure(const ComponentRow::Identity &identity,
                                              const ParticleEmitterComponent &component)
        {
            if (!identity.IsValid())
                return nullptr;

            if (ParticleEmitterScheduleRecord *existing = Find(identity))
                return existing;

            ParticleEmitterScheduleRecord record;
            record.identity = identity;
            record.burst_remaining = component.burst;
            const int index = records_.Add(record);
            return index >= 0 ? &records_[index] : nullptr;
        }

        /// 累积本次世界 Tick 并生成固定步计划。allow_submit=false 时只累积时间而不消费固定步，
        /// 避免前一提交仍在飞时覆盖 GPU 命令缓冲。
        bool AdvanceTick(const ComponentRow::Identity &identity,
                         const ParticleEmitterComponent &component,
                         const double delta_time,
                         const bool allow_submit,
                         ParticleEmitterTickOutput &out,
                         ParticleEmitterStatus &out_status)
        {
            out = ParticleEmitterTickOutput{};
            ParticleEmitterScheduleRecord *record = Find(identity);
            if (!record)
            {
                out_status = ParticleEmitterStatus::Pending;
                return false;
            }

            out.remaining_time = record->accumulated_time;

            if (!ValidateParticleEmitterConfig(component, nullptr))
            {
                out_status = ParticleEmitterStatus::InvalidConfig;
                return false;
            }

            if (!component.enabled)
            {
                out_status = ParticleEmitterStatus::Disabled;
                return false;
            }

            if (component.paused)
            {
                out_status = ParticleEmitterStatus::Paused;
                return true;
            }

            out_status = ParticleEmitterStatus::Running;

            if (!std::isfinite(delta_time) || delta_time <= 0.0)
                return true;

            record->accumulated_time += delta_time;
            ++record->ticks;
            out.remaining_time = record->accumulated_time;

            if (!allow_submit)
                return true;

            const double fixed_dt = static_cast<double>(component.fixed_dt);
            const double rate = static_cast<double>(component.rate);
            uint32_t step_count = 0u;

            while (record->accumulated_time + 1e-7 >= fixed_dt
                && step_count < component.max_substeps
                && step_count < kParticleEmitterMaxSubsteps)
            {
                record->accumulated_time -= fixed_dt;
                if (record->accumulated_time < 0.0)
                    record->accumulated_time = 0.0;

                const uint32_t burst = record->burst_remaining;
                record->burst_remaining = 0u;

                record->spawn_fraction += rate * fixed_dt;
                double whole = std::floor(record->spawn_fraction + 1e-9);
                if (whole < 0.0)
                    whole = 0.0;
                if (whole > static_cast<double>(UINT32_MAX))
                    whole = static_cast<double>(UINT32_MAX);
                const uint32_t rate_spawn = static_cast<uint32_t>(whole);
                record->spawn_fraction -= static_cast<double>(rate_spawn);
                if (record->spawn_fraction < 0.0)
                    record->spawn_fraction = 0.0;

                uint32_t spawn_count = burst;
                if (rate_spawn > UINT32_MAX - spawn_count)
                    spawn_count = UINT32_MAX;
                else
                    spawn_count += rate_spawn;

                ParticleEmitterSubstepPlan &step = out.substeps[step_count];
                step.spawn_count = spawn_count;
                step.spawn_step_id = record->next_step_id++;

                if (step_count == 0u)
                    out.first_step_id = step.spawn_step_id;
                out.total_spawn += spawn_count;
                ++step_count;
                ++record->total_steps;
                record->total_spawned += spawn_count;
            }

            out.substep_count = step_count;
            out.remaining_time = record->accumulated_time;
            record->last_tick_substeps = step_count;
            record->last_tick_spawn = out.total_spawn;
            return true;
        }
    };
}//namespace hgl::ecs
