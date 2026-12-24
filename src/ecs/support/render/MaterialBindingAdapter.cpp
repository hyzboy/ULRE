#include <hgl/ecs/support/render/MaterialBindingAdapter.h>

namespace hgl::ecs
{
    bool MaterialBindingAdapter::Bind(const EntityID entity_id,
                                      const MaterialDataResourceDeclaration &declaration)
    {
        if (!entity_id.IsValid())
            return false;

        if (declaration.IsEmpty())
            return Clear(entity_id);

        if (!declaration.IsBound())
            return false;

        Entry entry;
        entry.binding.ssbo_type = static_cast<decltype(entry.binding.ssbo_type)>(declaration.ssbo_type);
        entry.binding.ssbo_id = declaration.ssbo_id;
        entry.binding.data_index = declaration.data_index;
        if (!entry.binding.IsValid())
            return false;

        if (bindings.GetValuePointerByKey(entity_id))
            return bindings.Update(entity_id, entry);
        return bindings.Add(entity_id, entry);
    }

    bool MaterialBindingAdapter::Clear(const EntityID entity_id)
    {
        return entity_id.IsValid() ? bindings.DeleteByKey(entity_id) : false;
    }

    bool MaterialBindingAdapter::HasBinding(const EntityID entity_id) const
    {
        return Find(entity_id) != nullptr;
    }

    const hgl::scene::GlobalSSBOBinding *MaterialBindingAdapter::Find(const EntityID entity_id) const
    {
        if (!entity_id.IsValid())
            return nullptr;
        const Entry *entry = bindings.GetValuePointerByKey(entity_id);
        return entry ? &entry->binding : nullptr;
    }

    void MaterialBindingAdapter::ClearAll()
    {
        bindings.Clear();
    }
}//namespace hgl::ecs
