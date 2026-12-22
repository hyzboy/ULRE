#pragma once

#include <cstdint>

namespace hgl::ecs
{
    inline constexpr uint32_t kInvalidMaterialDataResourceRow = 0xFFFFFFFFu;

    /// Device-neutral declaration of a material data row referenced by an entity.
    /// GPU binding objects and runtime rows are resolved by the execution layer.
    struct MaterialDataResourceDeclaration
    {
        uint32_t ssbo_type = 0u;
        uint32_t ssbo_id = 0u;
        uint32_t data_index = kInvalidMaterialDataResourceRow;

        bool IsEmpty() const noexcept { return ssbo_id == 0u; }

        bool IsBound() const noexcept
        {
            return ssbo_id != 0u && data_index != kInvalidMaterialDataResourceRow;
        }

        void Clear() noexcept { *this = MaterialDataResourceDeclaration{}; }

        bool operator==(const MaterialDataResourceDeclaration &rhs) const noexcept
        {
            return ssbo_type == rhs.ssbo_type
                && ssbo_id == rhs.ssbo_id
                && data_index == rhs.data_index;
        }

        bool operator!=(const MaterialDataResourceDeclaration &rhs) const noexcept
        {
            return !(*this == rhs);
        }
    };
}//namespace hgl::ecs
