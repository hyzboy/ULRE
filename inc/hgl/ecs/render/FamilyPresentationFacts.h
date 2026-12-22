#pragma once

#include <hgl/render/planning/RenderPassRoute.h>
#include <hgl/render/planning/RenderPassSlot.h>
#include <hgl/type/ValueArray.h>
#include <cstdint>

namespace hgl::ecs::presentation
{
    /// Stable family identity for device-neutral presentation facts. Families keep
    /// their own execution pipelines; these facts never own GPU resources.
    enum class PresentationFamily : uint8_t
    {
        StaticMesh = 1,
        ModelTemplate = 2,
        DynamicMesh = 3,
        SplineMesh = 4,
        Particle = 5,
        ParticleGPU = 6,
        Impostor = 7,
        Line = 8,
        SimpleLine = 9,
        DebugLine = 10,
        Text = 11,
        HudText = 12,
        StatText = 13,
        Sprite2D = 14,
        Gizmo = 15,
    };

    /// Pointer-free facts exported by rendering families before execution.
    struct FamilyPresentationFacts
    {
        PresentationFamily family = PresentationFamily::StaticMesh;
        uint64_t stable_id = 0u;
        uint32_t pass_slot = RenderPassSlot::Main;
        RenderPassRoute pass_route = RenderPassRoute::Color;
        uint32_t sort_layer = 0u;
        uint64_t sort_depth = 0u;
        uint64_t revision = 0u;
        uint32_t item_count = 0u;
        bool visible = false;
        bool drawable = false;
    };

    struct FamilyPresentationSortKey
    {
        uint8_t pass_slot = 0u;
        uint8_t pass_route = 0u;
        uint32_t family = 0u;
        uint32_t sort_layer = 0u;
        uint64_t sort_depth = 0u;
        uint64_t stable_id = 0u;

        bool operator<(const FamilyPresentationSortKey &rhs) const noexcept
        {
            if (pass_slot != rhs.pass_slot) return pass_slot < rhs.pass_slot;
            if (pass_route != rhs.pass_route) return pass_route < rhs.pass_route;
            if (family != rhs.family) return family < rhs.family;
            if (sort_layer != rhs.sort_layer) return sort_layer < rhs.sort_layer;
            if (sort_depth != rhs.sort_depth) return sort_depth < rhs.sort_depth;
            return stable_id < rhs.stable_id;
        }
    };

    inline FamilyPresentationSortKey MakeFamilyPresentationSortKey(
        const FamilyPresentationFacts &facts) noexcept
    {
        FamilyPresentationSortKey key{};
        key.pass_slot = static_cast<uint8_t>(facts.pass_slot);
        key.pass_route = static_cast<uint8_t>(facts.pass_route);
        key.family = static_cast<uint32_t>(facts.family);
        key.sort_layer = facts.sort_layer;
        key.sort_depth = facts.sort_depth;
        key.stable_id = facts.stable_id;
        return key;
    }

    /// Stable-sort visible drawable family facts without touching family execution.
    inline void BuildFamilyPresentationCandidates(
        const ValueArray<FamilyPresentationFacts> &facts,
        ValueArray<FamilyPresentationFacts> &out) noexcept
    {
        out.Clear();
        const int count = facts.GetCount();
        for (int i = 0; i < count; ++i)
        {
            const FamilyPresentationFacts &fact = facts[i];
            if (!fact.visible || !fact.drawable)
                continue;

            const FamilyPresentationSortKey key = MakeFamilyPresentationSortKey(fact);
            int insert = out.GetCount();
            out.Add(fact);
            while (insert > 0 && key < MakeFamilyPresentationSortKey(out[insert - 1]))
            {
                out[insert] = out[insert - 1];
                --insert;
            }
            out[insert] = fact;
        }
    }
}
