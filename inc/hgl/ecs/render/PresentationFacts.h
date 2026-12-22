#pragma once

#include <hgl/core/EntityID.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/contracts/PrimitiveType.h>
#include <hgl/render/planning/RenderPassRoute.h>
#include <hgl/render/planning/RenderPassSlot.h>
#include <hgl/scene/assets/PrimitiveAssetSpec.h>

#include <cstdint>

namespace hgl::ecs::presentation
{
    enum class GeometryIdentitySource : uint8_t
    {
        Unbound = 0,
        Registered = 1,
        Inline = 2,
    };

    /// Device-neutral geometry identity. Inline assets use a caller-issued stable token,
    /// never a raw pointer or registry borrow.
    struct GeometryIdentityFacts
    {
        GeometryIdentitySource source = GeometryIdentitySource::Unbound;
        hgl::PrimitiveHandle primitive_handle{};
        hgl::GeometryHandle geometry_handle{};
        uint64_t inline_identity = 0u;

        bool IsBound() const noexcept
        {
            if (source == GeometryIdentitySource::Registered)
                return primitive_handle.IsValid() || geometry_handle.IsValid();
            if (source == GeometryIdentitySource::Inline)
                return inline_identity != 0u;
            return false;
        }

        void Clear() noexcept { *this = GeometryIdentityFacts{}; }
    };

    enum class MaterialRecipeSource : uint8_t
    {
        None = 0,
        AssetDefault = 1,
        AuthoredOverride = 2,
    };

    /// Pure material identity and authored row reference; no GPU row address or binding object.
    struct MaterialIdentityFacts
    {
        MaterialRecipeSource recipe_source = MaterialRecipeSource::None;
        hgl::MaterialRecipeHandle recipe_handle{};
        uint64_t recipe_hash = 0u;
        uint32_t authored_generation = 0u;

        bool has_data_resource = false;
        uint32_t data_resource_type = 0u;
        uint32_t data_resource_buffer = 0u;
        uint32_t data_resource_row = 0xFFFFFFFFu;

        bool HasRecipe() const noexcept
        {
            return recipe_source != MaterialRecipeSource::None;
        }

        bool HasMaterialSource() const noexcept
        {
            return HasRecipe() || has_data_resource;
        }

        void Clear() noexcept { *this = MaterialIdentityFacts{}; }
    };

    struct VariantFacts
    {
        uint32_t variant_index = 0u;
        hgl::scene::PrimitiveVariantPurpose purpose =
            hgl::scene::PrimitiveVariantPurpose::Surface;
        uint16_t lod_index = 0u;
    };

    struct TopologyFacts
    {
        hgl::render::PrimitiveType primitive_type =
            hgl::render::PrimitiveType::Triangles;
    };

    /// Read-only presentation facts for one entity/pass. Values stay safe across frames
    /// because they never retain pointers, registry leases or device handles.
    struct PresentationFacts
    {
        EntityID entity_id{};
        GeometryIdentityFacts geometry{};
        MaterialIdentityFacts material{};
        VariantFacts variant{};
        TopologyFacts topology{};
        bool visible = true;

        bool HasGeometryResource() const noexcept { return geometry.IsBound(); }
        bool HasMaterialResource() const noexcept { return material.HasMaterialSource(); }
        bool IsRenderable() const noexcept { return visible && HasGeometryResource(); }
    };

    /// Stable, pointer-free lexicographic ordering facts for a presentation candidate.
    struct PresentationSortKey
    {
        uint32_t pass_slot = RenderPassSlot::Main;
        RenderPassRoute pass_route = RenderPassRoute::Color;
        uint32_t variant_index = 0u;
        uint8_t purpose = 0u;
        uint8_t lod_index_low = 0u;
        uint8_t lod_index_high = 0u;
        uint32_t topology = 0u;

        uint8_t geometry_source = 0u;
        uint64_t primitive_high = 0u;
        uint64_t primitive_low = 0u;
        uint64_t geometry_high = 0u;
        uint64_t geometry_low = 0u;
        uint64_t inline_identity = 0u;

        uint8_t material_has_recipe = 0u;
        uint8_t material_source = 0u;
        uint64_t recipe_high = 0u;
        uint64_t recipe_low = 0u;
        uint64_t recipe_hash = 0u;
        uint32_t authored_generation = 0u;
        uint8_t has_data_resource = 0u;
        uint32_t data_resource_type = 0u;
        uint32_t data_resource_buffer = 0u;
        uint32_t data_resource_row = 0u;

        uint32_t entity_index = 0u;
        uint32_t entity_generation = 0u;

        bool operator==(const PresentationSortKey &rhs) const noexcept
        {
            return pass_slot == rhs.pass_slot
                && pass_route == rhs.pass_route
                && variant_index == rhs.variant_index
                && purpose == rhs.purpose
                && lod_index_low == rhs.lod_index_low
                && lod_index_high == rhs.lod_index_high
                && topology == rhs.topology
                && geometry_source == rhs.geometry_source
                && primitive_high == rhs.primitive_high
                && primitive_low == rhs.primitive_low
                && geometry_high == rhs.geometry_high
                && geometry_low == rhs.geometry_low
                && inline_identity == rhs.inline_identity
                && material_has_recipe == rhs.material_has_recipe
                && material_source == rhs.material_source
                && recipe_high == rhs.recipe_high
                && recipe_low == rhs.recipe_low
                && recipe_hash == rhs.recipe_hash
                && authored_generation == rhs.authored_generation
                && has_data_resource == rhs.has_data_resource
                && data_resource_type == rhs.data_resource_type
                && data_resource_buffer == rhs.data_resource_buffer
                && data_resource_row == rhs.data_resource_row
                && entity_index == rhs.entity_index
                && entity_generation == rhs.entity_generation;
        }

        bool operator!=(const PresentationSortKey &rhs) const noexcept
        {
            return !(*this == rhs);
        }

        bool operator<(const PresentationSortKey &rhs) const noexcept
        {
            if (pass_slot != rhs.pass_slot) return pass_slot < rhs.pass_slot;
            if (pass_route != rhs.pass_route) return pass_route < rhs.pass_route;
            if (variant_index != rhs.variant_index) return variant_index < rhs.variant_index;
            if (purpose != rhs.purpose) return purpose < rhs.purpose;
            if (lod_index_low != rhs.lod_index_low) return lod_index_low < rhs.lod_index_low;
            if (lod_index_high != rhs.lod_index_high) return lod_index_high < rhs.lod_index_high;
            if (topology != rhs.topology) return topology < rhs.topology;
            if (geometry_source != rhs.geometry_source) return geometry_source < rhs.geometry_source;
            if (primitive_high != rhs.primitive_high) return primitive_high < rhs.primitive_high;
            if (primitive_low != rhs.primitive_low) return primitive_low < rhs.primitive_low;
            if (geometry_high != rhs.geometry_high) return geometry_high < rhs.geometry_high;
            if (geometry_low != rhs.geometry_low) return geometry_low < rhs.geometry_low;
            if (inline_identity != rhs.inline_identity) return inline_identity < rhs.inline_identity;
            if (material_has_recipe != rhs.material_has_recipe) return material_has_recipe < rhs.material_has_recipe;
            if (material_source != rhs.material_source) return material_source < rhs.material_source;
            if (recipe_high != rhs.recipe_high) return recipe_high < rhs.recipe_high;
            if (recipe_low != rhs.recipe_low) return recipe_low < rhs.recipe_low;
            if (recipe_hash != rhs.recipe_hash) return recipe_hash < rhs.recipe_hash;
            if (authored_generation != rhs.authored_generation) return authored_generation < rhs.authored_generation;
            if (has_data_resource != rhs.has_data_resource) return has_data_resource < rhs.has_data_resource;
            if (data_resource_type != rhs.data_resource_type) return data_resource_type < rhs.data_resource_type;
            if (data_resource_buffer != rhs.data_resource_buffer) return data_resource_buffer < rhs.data_resource_buffer;
            if (data_resource_row != rhs.data_resource_row) return data_resource_row < rhs.data_resource_row;
            if (entity_index != rhs.entity_index) return entity_index < rhs.entity_index;
            return entity_generation < rhs.entity_generation;
        }
    };

    inline PresentationSortKey MakePresentationSortKey(
        const PresentationFacts &facts,
        const uint32_t pass_slot = RenderPassSlot::Main,
        const RenderPassRoute pass_route = RenderPassRoute::Color) noexcept
    {
        PresentationSortKey key{};
        key.pass_slot = pass_slot;
        key.pass_route = pass_route;
        key.variant_index = facts.variant.variant_index;
        key.purpose = static_cast<uint8_t>(facts.variant.purpose);
        key.lod_index_low = static_cast<uint8_t>(facts.variant.lod_index & 0xFFu);
        key.lod_index_high = static_cast<uint8_t>((facts.variant.lod_index >> 8u) & 0xFFu);
        key.topology = static_cast<uint32_t>(facts.topology.primitive_type);

        key.geometry_source = static_cast<uint8_t>(facts.geometry.source);
        key.primitive_high = facts.geometry.primitive_handle.HighWord();
        key.primitive_low = facts.geometry.primitive_handle.LowWord();
        key.geometry_high = facts.geometry.geometry_handle.HighWord();
        key.geometry_low = facts.geometry.geometry_handle.LowWord();
        key.inline_identity = facts.geometry.inline_identity;

        key.material_has_recipe = facts.material.HasRecipe() ? 1u : 0u;
        key.material_source = static_cast<uint8_t>(facts.material.recipe_source);
        key.recipe_high = facts.material.recipe_handle.HighWord();
        key.recipe_low = facts.material.recipe_handle.LowWord();
        key.recipe_hash = facts.material.recipe_hash;
        key.authored_generation = facts.material.authored_generation;
        key.has_data_resource = facts.material.has_data_resource ? 1u : 0u;
        key.data_resource_type = facts.material.data_resource_type;
        key.data_resource_buffer = facts.material.data_resource_buffer;
        key.data_resource_row = facts.material.data_resource_row;

        key.entity_index = facts.entity_id.index;
        key.entity_generation = facts.entity_id.generation;
        return key;
    }

    /// Read-only candidate built from value-only facts for one pass.
    struct PresentationCandidate
    {
        PresentationFacts facts{};
        PresentationSortKey sort_key{};
    };

    /// Filter renderable facts and stable-sort by identity/variant/pass facts.
    /// No registry, lease, device handle or raw entity pointer is retained.
    inline void BuildPresentationCandidates(
        const hgl::ValueArray<PresentationFacts> &facts,
        const uint32_t pass_slot,
        const RenderPassRoute pass_route,
        hgl::ValueArray<PresentationCandidate> &out) noexcept
    {
        out.Clear();
        const int count = facts.GetCount();
        for (int i = 0; i < count; ++i)
        {
            if (!facts[i].IsRenderable())
                continue;

            PresentationCandidate candidate{};
            candidate.facts = facts[i];
            candidate.sort_key = MakePresentationSortKey(facts[i], pass_slot, pass_route);

            int insert = out.GetCount();
            out.Add(candidate);
            while (insert > 0 && candidate.sort_key < out[insert - 1].sort_key)
            {
                out[insert] = out[insert - 1];
                --insert;
            }
            out[insert] = candidate;
        }
    }
}//namespace hgl::ecs::presentation
