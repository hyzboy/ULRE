/**
 * R30: device-neutral presentation facts with/without resources.
 * Links only ULRE.ECS.Render; no asset registry, renderer or Vulkan implementation.
 */

#include <hgl/ecs/render/PresentationFacts.h>
#include <hgl/ecs/render/MaterialAuthoringDeclaration.h>
#include <hgl/ecs/core/ECSCoreContext.h>
#include <hgl/type/ValueArray.h>
#include <hgl/log/Log.h>

#if defined(VK_HEADER_VERSION) || defined(VULKAN_H_)
#error "PresentationFacts fixture must remain device/Vulkan-neutral"
#endif

namespace
{
    using namespace hgl;
    using namespace hgl::ecs;
    using namespace hgl::ecs::presentation;

    bool Check(const bool condition, const char *message)
    {
        if (condition)
            return true;
        GLogError(u8"[TestPresentationFacts] %s", message);
        return false;
    }

    void StableSort(ValueArray<PresentationSortKey> &keys)
    {
        for (int i = 1; i < keys.GetCount(); ++i)
        {
            PresentationSortKey current = keys[i];
            int j = i - 1;
            while (j >= 0 && current < keys[j])
            {
                keys[j + 1] = keys[j];
                --j;
            }
            keys[j + 1] = current;
        }
    }
}//namespace

int main()
{
    MaterialDataResourceDeclaration declaration{};
    declaration.ssbo_type = 1u;
    declaration.ssbo_id = 2u;
    declaration.data_index = 3u;
    if (!Check(declaration.IsBound(), "pure sheet declaration must stay usable without device bindings"))
        return 12;

    ECSCoreContext world("PresentationFactsWorld");
    Entity *owned = world.CreateEntity("OwnedGeometry");
    Entity *missing = world.CreateEntity("MissingGeometry");
    Entity *inline_entity = world.CreateEntity("InlineGeometry");
    if (!owned || !missing || !inline_entity)
    {
        GLogError(u8"[TestPresentationFacts] entity creation failed");
        return 1;
    }

    const PrimitiveHandle primitive =
        PrimitiveHandle::Make(7u, {3u, 5u});
    const GeometryHandle geometry =
        GeometryHandle::Make(7u, {9u, 2u});
    if (!Check(primitive.IsValid() && geometry.IsValid(),
               "registered fixture handles must be valid"))
        return 2;

    PresentationFacts with_resource{};
    with_resource.entity_id = owned->GetEntityID();
    with_resource.geometry.source = GeometryIdentitySource::Registered;
    with_resource.geometry.primitive_handle = primitive;
    with_resource.geometry.geometry_handle = geometry;
    with_resource.variant.variant_index = 2u;
    with_resource.variant.purpose =
        hgl::scene::PrimitiveVariantPurpose::ShadowCaster;
    with_resource.variant.lod_index = 3u;
    with_resource.topology.primitive_type =
        hgl::render::PrimitiveType::TriangleStrip;
    with_resource.material.recipe_source =
        MaterialRecipeSource::AuthoredOverride;
    with_resource.material.recipe_handle =
        hgl::MaterialRecipeHandle::Make(7u, {4u, 8u});
    with_resource.material.recipe_hash = 0x123456789ABCDEF0ull;
    with_resource.material.authored_generation = 11u;
    with_resource.material.has_data_resource = true;
    with_resource.material.data_resource_type = 3u;
    with_resource.material.data_resource_buffer = 21u;
    with_resource.material.data_resource_row = 4u;

    if (!Check(with_resource.HasGeometryResource(), "registered geometry must be bound")
        || !Check(with_resource.HasMaterialResource(), "authored material must be present")
        || !Check(with_resource.IsRenderable(), "visible entity with geometry must be renderable"))
        return 3;

    PresentationFacts absent{};
    absent.entity_id = missing->GetEntityID();
    if (!Check(!absent.HasGeometryResource(), "empty geometry must be unbound")
        || !Check(!absent.HasMaterialResource(), "empty material must be absent")
        || !Check(!absent.IsRenderable(), "entity without geometry must not render"))
        return 4;

    PresentationFacts inline_fact{};
    inline_fact.entity_id = inline_entity->GetEntityID();
    inline_fact.geometry.source = GeometryIdentitySource::Inline;
    inline_fact.geometry.inline_identity = 0xC0FFEEu;
    if (!Check(inline_fact.HasGeometryResource(), "inline token must bind geometry")
        || !Check(!inline_fact.HasMaterialResource(), "inline geometry alone has no material source")
        || !Check(inline_fact.IsRenderable(), "inline geometry is renderable without a material override"))
        return 5;

    PresentationFacts invalid_registered{};
    invalid_registered.geometry.source = GeometryIdentitySource::Registered;
    if (!Check(!invalid_registered.HasGeometryResource(),
               "registered source with invalid handles must stay unbound"))
        return 6;

    PresentationFacts hidden = with_resource;
    hidden.visible = false;
    if (!Check(!hidden.IsRenderable(), "hidden facts must not be renderable"))
        return 7;

    PresentationFacts shadow = with_resource;
    shadow.entity_id = EntityID(17u, 4u);
    shadow.variant.variant_index = 1u;
    shadow.variant.purpose = hgl::scene::PrimitiveVariantPurpose::DepthOnly;
    shadow.topology.primitive_type = hgl::render::PrimitiveType::Triangles;

    PresentationFacts later_entity = with_resource;
    later_entity.entity_id = EntityID(18u, 1u);

    const PresentationSortKey key_color = MakePresentationSortKey(with_resource);
    const PresentationSortKey key_shadow = MakePresentationSortKey(
        shadow, RenderPassSlot::Shadow, RenderPassRoute::ShadowMap);
    const PresentationSortKey key_same_fields_new_entity =
        MakePresentationSortKey(later_entity);
    const PresentationSortKey key_color_copy = MakePresentationSortKey(with_resource);

    if (!Check(key_color == key_color_copy, "same facts must produce identical sort keys")
        || !Check(key_color != key_shadow, "different pass/variant facts must produce different keys")
        || !Check(key_color < key_shadow, "main pass must sort before shadow pass")
        || !Check(key_color < key_same_fields_new_entity,
                  "entity identity must break ties deterministically"))
        return 8;

    ValueArray<PresentationSortKey> forward;
    forward.Add(key_shadow);
    forward.Add(key_color);
    forward.Add(key_same_fields_new_entity);
    StableSort(forward);

    ValueArray<PresentationSortKey> reverse;
    reverse.Add(key_same_fields_new_entity);
    reverse.Add(key_color);
    reverse.Add(key_shadow);
    StableSort(reverse);

    if (!Check(forward.GetCount() == 3 && reverse.GetCount() == 3,
               "sort fixture requires three keys"))
        return 9;
    for (int i = 0; i < 3; ++i)
    {
        if (!Check(forward[i] == reverse[i],
                   "sort result must not depend on insertion order"))
            return 10;
    }
    if (!Check(forward[0] == key_color
            && forward[1] == key_same_fields_new_entity
            && forward[2] == key_shadow,
               "sorted order must be main/earlier entity then shadow"))
        return 11;

    {
        ValueArray<PresentationFacts> facts_input;
        facts_input.Add(shadow);
        facts_input.Add(with_resource);
        facts_input.Add(hidden);
        PresentationFacts line = with_resource;
        line.entity_id = EntityID(19u, 1u);
        line.variant.variant_index = 3u;
        line.topology.primitive_type = hgl::render::PrimitiveType::Lines;
        facts_input.Add(line);

        ValueArray<PresentationCandidate> main_candidates;
        BuildPresentationCandidates(facts_input, RenderPassSlot::Main,
                                    RenderPassRoute::Color, main_candidates);
        ValueArray<PresentationFacts> reversed_input;
        for (int i = facts_input.GetCount() - 1; i >= 0; --i)
            reversed_input.Add(facts_input[i]);

        ValueArray<PresentationCandidate> main_reversed;
        BuildPresentationCandidates(reversed_input, RenderPassSlot::Main,
                                    RenderPassRoute::Color, main_reversed);

        if (!Check(main_candidates.GetCount() == 3
                && main_candidates.GetCount() == main_reversed.GetCount()
                && main_candidates[0].facts.entity_id == shadow.entity_id
                && main_candidates[0].facts.variant.variant_index == 1u
                && main_candidates[1].facts.entity_id == with_resource.entity_id
                && main_candidates[1].facts.variant.variant_index == 2u
                && main_candidates[2].facts.entity_id == line.entity_id
                && main_candidates[2].facts.variant.variant_index == 3u
                && main_candidates[2].facts.topology.primitive_type
                    == hgl::render::PrimitiveType::Lines,
                   "candidate extraction must filter hidden facts and keep entity/variant facts"))
            return 13;

        for (int i = 0; i < main_candidates.GetCount(); ++i)
        {
            if (!Check(main_candidates[i].sort_key == main_reversed[i].sort_key,
                       "candidate order must be insertion-independent"))
                return 14;
        }

        ValueArray<PresentationCandidate> shadow_candidates;
        BuildPresentationCandidates(facts_input, RenderPassSlot::Shadow,
                                    RenderPassRoute::ShadowMap, shadow_candidates);
        if (!Check(shadow_candidates.GetCount() == 3
                && shadow_candidates[0].sort_key.pass_slot == RenderPassSlot::Shadow
                && shadow_candidates[0].sort_key.pass_route == RenderPassRoute::ShadowMap
                && shadow_candidates[0].facts.variant.purpose
                    == hgl::scene::PrimitiveVariantPurpose::DepthOnly,
                   "candidate pass facts must preserve shadow pass route and variant purpose"))
            return 15;
    }

    GLogInfo(u8"[TestPresentationFacts] presentation facts no-device contract passed");
    return 0;
}
