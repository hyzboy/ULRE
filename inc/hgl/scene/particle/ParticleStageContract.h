#pragma once

#include<hgl/scene/particle/ParticleAttributeContract.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene::particle
{
    /// 执行阶段按时间顺序固定，不允许调用方改变阶段次序。
    enum class ParticleModuleStage : uint32_t
    {
        EmitterSpawn = 0,
        EmitterUpdate,
        ParticleSpawn,
        ParticleUpdate,
        ParticleCompact,
        RenderBuild,
        Count
    };

    enum class ParticleModuleDomain : uint32_t
    {
        System = 0,
        Emitter,
        Particle,
        View
    };

    /// 最小模块种类集合；新增种类必须同时在 MakeParticleModuleDesc 中给出
    /// 确定的读写属性集合和阶段。
    enum class ParticleModuleKind : uint32_t
    {
        SpawnDefaults = 0,
        Gravity,
        Wind,
        PointAttractor,
        Drag,
        Vortex,
        CurlNoise,
        VelocityClamp,
        IntegrateMotion,
        AgeCurves,
        Count
    };

    /// 影响器参数采用固定 8 float 向量，复杂类型后续通过显式扩展描述符加入。
    struct ParticleModuleDesc
    {
        ParticleModuleKind kind = ParticleModuleKind::SpawnDefaults;
        ParticleModuleStage stage = ParticleModuleStage::EmitterSpawn;
        ParticleModuleDomain domain = ParticleModuleDomain::System;
        uint32_t reads = 0u;
        uint32_t writes = 0u;
        uint32_t emitter_index = 0u;
        float params[8] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
        uint32_t _pad[2] = { 0u, 0u };
    };
    static_assert(sizeof(ParticleModuleDesc) == 64u, "ParticleModuleDesc GPU ABI must be 64 bytes");
    static_assert(offsetof(ParticleModuleDesc, params) == 24u);

    inline bool IsValidParticleStage(const ParticleModuleStage stage) noexcept
    {
        return static_cast<uint32_t>(stage) < static_cast<uint32_t>(ParticleModuleStage::Count);
    }

    inline bool IsParticleUserModuleStage(const ParticleModuleStage stage) noexcept
    {
        return stage == ParticleModuleStage::EmitterSpawn
            || stage == ParticleModuleStage::EmitterUpdate
            || stage == ParticleModuleStage::ParticleSpawn
            || stage == ParticleModuleStage::ParticleUpdate;
    }

    inline ParticleModuleDesc MakeParticleModuleDesc(const ParticleModuleKind kind,
                                                     const uint32_t emitter_index = 0u) noexcept
    {
        ParticleModuleDesc d;
        d.kind = kind;
        d.emitter_index = emitter_index;
        d.stage = ParticleModuleStage::ParticleUpdate;
        d.domain = ParticleModuleDomain::Particle;

        const uint32_t pos = ParticleAttributeBit(ParticleAttribute::Position);
        const uint32_t vel = ParticleAttributeBit(ParticleAttribute::Velocity);
        const uint32_t rot = ParticleAttributeBit(ParticleAttribute::Rotation);
        const uint32_t ang = ParticleAttributeBit(ParticleAttribute::AngularVelocity);
        const uint32_t siz = ParticleAttributeBit(ParticleAttribute::PixelSize);
        const uint32_t col = ParticleAttributeBit(ParticleAttribute::Color);
        const uint32_t age = ParticleAttributeBit(ParticleAttribute::Age);
        const uint32_t life = ParticleAttributeBit(ParticleAttribute::Lifetime);
        const uint32_t seed = ParticleAttributeBit(ParticleAttribute::Seed);
        const uint32_t id = ParticleAttributeBit(ParticleAttribute::StableID);
        const uint32_t layer = ParticleAttributeBit(ParticleAttribute::TextureLayer);
        const uint32_t flags = ParticleAttributeBit(ParticleAttribute::StateFlags);

        switch (kind)
        {
        case ParticleModuleKind::SpawnDefaults:
            d.stage = ParticleModuleStage::ParticleSpawn;
            d.domain = ParticleModuleDomain::Particle;
            d.writes = pos | vel | rot | ang | siz | col | age | life | seed | id | layer | flags;
            break;
        case ParticleModuleKind::Gravity:
        case ParticleModuleKind::Wind:
        case ParticleModuleKind::Drag:
        case ParticleModuleKind::Vortex:
        case ParticleModuleKind::CurlNoise:
            d.reads = vel;
            d.writes = vel;
            break;
        case ParticleModuleKind::PointAttractor:
            d.reads = pos | vel;
            d.writes = vel;
            break;
        case ParticleModuleKind::VelocityClamp:
            d.reads = vel;
            d.writes = vel;
            break;
        case ParticleModuleKind::IntegrateMotion:
            d.reads = pos | vel | rot | ang;
            d.writes = pos | rot;
            break;
        case ParticleModuleKind::AgeCurves:
            d.reads = age | life;
            d.writes = siz | col | layer;
            break;
        default:
            d.stage = ParticleModuleStage::Count;
            break;
        }
        return d;
    }

    struct ParticleModulePlan
    {
        ValueArray<ParticleModuleDesc> modules;

        bool Append(const ParticleModuleDesc &desc)
        {
            return modules.Add(desc) >= 0;
        }

        uint32_t GetCount() const { return static_cast<uint32_t>(modules.GetCount()); }
        const ParticleModuleDesc *Get(const uint32_t index) const
        {
            return index < GetCount() ? &modules.GetData()[index] : nullptr;
        }
    };

    struct ParticleModuleValidation
    {
        bool valid = true;
        uint32_t offending_index = UINT32_MAX;
        const char *reason = nullptr;
    };

    /// 校验执行计划：阶段必须非递减；用户模块只允许在四个用户阶段；
    /// 不允许混入内部 Compact/Render 阶段；每步最多一个 IntegrateMotion，
    /// 避免多个影响器各自重复积分。同一阶段的模块严格按数组顺序执行，
    /// 多个模块写同一属性是允许的（后者读到的必是前者写入后的值）。
    inline ParticleModuleValidation ValidateParticleModulePlan(const ParticleModulePlan &plan) noexcept
    {
        ParticleModuleValidation result;
        uint32_t previous_stage = 0u;
        bool first = true;
        uint32_t integrate_count = 0u;

        for (uint32_t i = 0u; i < plan.GetCount(); ++i)
        {
            const ParticleModuleDesc &m = plan.modules.GetData()[i];
            if (!IsValidParticleStage(m.stage) || !IsParticleUserModuleStage(m.stage))
            {
                result = { false, i, "module_stage_not_user_stage" };
                return result;
            }
            const uint32_t stage_value = static_cast<uint32_t>(m.stage);
            if (!first && stage_value < previous_stage)
            {
                result = { false, i, "stage_order_decreasing" };
                return result;
            }
            previous_stage = stage_value;
            first = false;

            if (static_cast<uint32_t>(m.kind) >= static_cast<uint32_t>(ParticleModuleKind::Count))
            {
                result = { false, i, "unknown_module_kind" };
                return result;
            }
            if (m.reads == 0u && m.writes == 0u)
            {
                result = { false, i, "module_has_no_attributes" };
                return result;
            }
            if ((m.reads & ~kParticleAttributeAllMask) != 0u
             || (m.writes & ~kParticleAttributeAllMask) != 0u)
            {
                result = { false, i, "module_attribute_domain_invalid" };
                return result;
            }

            if (m.stage == ParticleModuleStage::ParticleSpawn
             || m.stage == ParticleModuleStage::ParticleUpdate)
            {
                if (m.domain != ParticleModuleDomain::Particle)
                {
                    result = { false, i, "particle_stage_requires_particle_domain" };
                    return result;
                }
                if (m.stage == ParticleModuleStage::ParticleUpdate
                 && m.kind == ParticleModuleKind::IntegrateMotion)
                    ++integrate_count;
            }
            else if (m.domain != ParticleModuleDomain::Emitter
                  && m.domain != ParticleModuleDomain::System)
            {
                result = { false, i, "emitter_stage_requires_emitter_domain" };
                return result;
            }

            const ParticleModuleDesc reference = MakeParticleModuleDesc(m.kind, m.emitter_index);
            if (m.reads != reference.reads || m.writes != reference.writes
             || m.stage != reference.stage || m.domain != reference.domain)
            {
                result = { false, i, "module_access_does_not_match_kind" };
                return result;
            }
        }

        if (integrate_count > 1u)
        {
            result = { false, UINT32_MAX, "multiple_integrate_motion_modules" };
            return result;
        }
        return result;
    }

    /// 推荐的基础更新顺序：力的影响器（按需要）→ 速度约束 → 统一运动积分 → 外观曲线。
    inline ParticleModulePlan MakeBasicParticleUpdatePlan()
    {
        ParticleModulePlan plan;
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::SpawnDefaults));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::Gravity));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::Wind));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::PointAttractor));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::Drag));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::Vortex));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::CurlNoise));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::VelocityClamp));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::IntegrateMotion));
        plan.Append(MakeParticleModuleDesc(ParticleModuleKind::AgeCurves));
        return plan;
    }
}
