#pragma once

#include<hgl/CoreType.h>
#include<glm/glm.hpp>
#include<glm/gtc/quaternion.hpp>
#include<cstddef>

namespace hgl::scene::particle
{
    /// GPU 粒子模拟的结构化状态行（128B，16B 对齐）。
    /// 与 64B 渲染行 InstanceTransformRow 分离：影响器/生命周期只改本行，
    /// 渲染准备阶段再把本行转换为实例变换与外观数据。
    enum class ParticleAttribute : uint32_t
    {
        Position = 0,
        Velocity,
        Rotation,
        AngularVelocity,
        PixelSize,
        Color,
        Age,
        Lifetime,
        Seed,
        StableID,
        TextureLayer,
        StateFlags,
        Count
    };

    inline constexpr uint32_t ParticleAttributeBit(const ParticleAttribute attribute) noexcept
    {
        return 1u << static_cast<uint32_t>(attribute);
    }

    inline constexpr uint32_t kParticleAttributeAllMask =
        (1u << static_cast<uint32_t>(ParticleAttribute::Count)) - 1u;

    enum class ParticleStateFlag : uint32_t
    {
        Alive = 1u << 0,
        JustSpawned = 1u << 1,
        DeadPendingRecycle = 1u << 2
    };

    struct alignas(16) ParticleState
    {
        float position[3]        = { 0.0f, 0.0f, 0.0f };
        float _pad_position      = 0.0f;

        float velocity[3]        = { 0.0f, 0.0f, 0.0f };
        float age                = 0.0f;

        float rotation[4]        = { 0.0f, 0.0f, 0.0f, 1.0f }; // quaternion xyzw
        float angular_velocity[3] = { 0.0f, 0.0f, 0.0f };
        float lifetime           = 1.0f;

        float pixel_size[2]      = { 32.0f, 32.0f };
        uint32_t texture_layer   = 0u;
        uint32_t state_flags     = 0u;

        float color[4]           = { 1.0f, 1.0f, 1.0f, 1.0f };
        float seed               = 0.0f; // deterministic per-particle random seed
        uint32_t stable_id       = 0u;   // identity survives swap-remove compaction
        uint32_t _reserved[6]    = { 0u, 0u, 0u, 0u, 0u, 0u };
    };

    static_assert(sizeof(ParticleState) == 128u, "ParticleState ABI must be 128 bytes");
    static_assert(alignof(ParticleState) == 16u, "ParticleState ABI must be 16-byte aligned");
    static_assert(offsetof(ParticleState, position) == 0u);
    static_assert(offsetof(ParticleState, velocity) == 16u);
    static_assert(offsetof(ParticleState, age) == 28u);
    static_assert(offsetof(ParticleState, rotation) == 32u);
    static_assert(offsetof(ParticleState, angular_velocity) == 48u);
    static_assert(offsetof(ParticleState, lifetime) == 60u);
    static_assert(offsetof(ParticleState, pixel_size) == 64u);
    static_assert(offsetof(ParticleState, texture_layer) == 72u);
    static_assert(offsetof(ParticleState, state_flags) == 76u);
    static_assert(offsetof(ParticleState, color) == 80u);
    static_assert(offsetof(ParticleState, seed) == 96u);
    static_assert(offsetof(ParticleState, stable_id) == 100u);

    enum class ParticleAttributeType : uint32_t
    {
        Float32,
        Uint32
    };

    struct ParticleAttributeSlice
    {
        ParticleAttribute attribute = ParticleAttribute::Position;
        ParticleAttributeType type = ParticleAttributeType::Float32;
        uint32_t offset = 0u;
        uint32_t components = 0u;
    };

    struct ParticleAttributeLayout
    {
        uint32_t enabled_mask = 0u;
        uint32_t stride = 0u;
        uint32_t slice_count = 0u;
        ParticleAttributeSlice slices[static_cast<uint32_t>(ParticleAttribute::Count)]{};

        bool Has(const ParticleAttribute attribute) const noexcept
        {
            return (enabled_mask & ParticleAttributeBit(attribute)) != 0u;
        }

        const ParticleAttributeSlice *Find(const ParticleAttribute attribute) const noexcept
        {
            for (uint32_t i = 0u; i < slice_count; ++i)
                if (slices[i].attribute == attribute)
                    return &slices[i];
            return nullptr;
        }
    };

    /// 固定结构化布局描述；所有偏移与 C++ ABI 及 GLSL ParticleState 同构。
    inline ParticleAttributeLayout BuildParticleStateLayout() noexcept
    {
        ParticleAttributeLayout layout;
        layout.enabled_mask = kParticleAttributeAllMask;
        layout.stride = sizeof(ParticleState);
        const struct { ParticleAttribute attr; ParticleAttributeType type; uint32_t offset; uint32_t comps; } desc[] =
        {
            { ParticleAttribute::Position,        ParticleAttributeType::Float32, offsetof(ParticleState, position), 3u },
            { ParticleAttribute::Velocity,        ParticleAttributeType::Float32, offsetof(ParticleState, velocity), 3u },
            { ParticleAttribute::Rotation,        ParticleAttributeType::Float32, offsetof(ParticleState, rotation), 4u },
            { ParticleAttribute::AngularVelocity, ParticleAttributeType::Float32, offsetof(ParticleState, angular_velocity), 3u },
            { ParticleAttribute::PixelSize,       ParticleAttributeType::Float32, offsetof(ParticleState, pixel_size), 2u },
            { ParticleAttribute::Color,           ParticleAttributeType::Float32, offsetof(ParticleState, color), 4u },
            { ParticleAttribute::Age,             ParticleAttributeType::Float32, offsetof(ParticleState, age), 1u },
            { ParticleAttribute::Lifetime,        ParticleAttributeType::Float32, offsetof(ParticleState, lifetime), 1u },
            { ParticleAttribute::Seed,            ParticleAttributeType::Float32, offsetof(ParticleState, seed), 1u },
            { ParticleAttribute::StableID,        ParticleAttributeType::Uint32,  offsetof(ParticleState, stable_id), 1u },
            { ParticleAttribute::TextureLayer,    ParticleAttributeType::Uint32,  offsetof(ParticleState, texture_layer), 1u },
            { ParticleAttribute::StateFlags,      ParticleAttributeType::Uint32,  offsetof(ParticleState, state_flags), 1u }
        };
        constexpr uint32_t count = static_cast<uint32_t>(sizeof(desc) / sizeof(desc[0]));
        for (uint32_t i = 0u; i < count; ++i)
        {
            layout.slices[i] = { desc[i].attr, desc[i].type, desc[i].offset, desc[i].comps };
            ++layout.slice_count;
        }
        return layout;
    }

    inline const char *GetParticleAttributeName(const ParticleAttribute attribute) noexcept
    {
        switch (attribute)
        {
        case ParticleAttribute::Position: return "position";
        case ParticleAttribute::Velocity: return "velocity";
        case ParticleAttribute::Rotation: return "rotation";
        case ParticleAttribute::AngularVelocity: return "angular_velocity";
        case ParticleAttribute::PixelSize: return "pixel_size";
        case ParticleAttribute::Color: return "color";
        case ParticleAttribute::Age: return "age";
        case ParticleAttribute::Lifetime: return "lifetime";
        case ParticleAttribute::Seed: return "seed";
        case ParticleAttribute::StableID: return "stable_id";
        case ParticleAttribute::TextureLayer: return "texture_layer";
        case ParticleAttribute::StateFlags: return "state_flags";
        default: return "unknown";
        }
    }
}
