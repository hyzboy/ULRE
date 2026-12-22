#pragma once

#include <hgl/core/EntityID.h>
#include <hgl/ecs/render/MaterialAuthoringDeclaration.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/type/UnorderedMap.h>

#include <cstdint>

namespace hgl::ecs
{
    /**
     * Per-world execution-side binding for material data rows.
     * Authoring records only declare a row identity; the concrete GlobalSSBOBinding
     * lives here and is cleared with the owning world or entity.
     */
    class MaterialBindingAdapter
    {
        struct Entry
        {
            hgl::scene::GlobalSSBOBinding binding{};
        };

        hgl::UnorderedMap<EntityID, Entry> bindings;

    public:
        bool Bind(EntityID entity_id, const MaterialDataResourceDeclaration &declaration);
        bool Clear(EntityID entity_id);

        bool HasBinding(EntityID entity_id) const;
        const hgl::scene::GlobalSSBOBinding *Find(EntityID entity_id) const;

        uint32_t GetBindingCount() const { return static_cast<uint32_t>(bindings.GetCount()); }
        void ClearAll();
    };
}//namespace hgl::ecs
