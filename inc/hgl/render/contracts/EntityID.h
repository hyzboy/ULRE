#pragma once

#include <cstdint>
#include <functional>
#include <limits>

namespace hgl::render
{
    /// Shared lightweight entity handle contract (index + generation).
    struct EntityID
    {
        uint32_t index = UINT32_MAX;
        uint32_t generation = 0;

        EntityID() = default;
        constexpr EntityID(uint32_t idx, uint32_t gen = 0)
            : index(idx), generation(gen) {}

        constexpr bool IsValid() const { return index != UINT32_MAX; }

        constexpr static EntityID Invalid() { return EntityID(UINT32_MAX, 0); }

        constexpr bool operator==(const EntityID& other) const
        {
            return index == other.index && generation == other.generation;
        }

        constexpr bool operator!=(const EntityID& other) const
        {
            return !(*this == other);
        }

        constexpr bool operator<(const EntityID& other) const
        {
            if (index != other.index) return index < other.index;
            return generation < other.generation;
        }
    };
}

namespace std
{
    template<>
    struct hash<hgl::render::EntityID>
    {
        size_t operator()(const hgl::render::EntityID& id) const
        {
            return (static_cast<size_t>(id.index) << 32) | static_cast<size_t>(id.generation);
        }
    };
}
