#pragma once

#include<hgl/math/NumericValidity.h>
#include<cstdint>

namespace hgl::scene::render
{
    using ShadowOwnerId = uint64_t;
    constexpr ShadowOwnerId kInvalidShadowOwnerId = 0u;

    /// Reversed-Z depth contract: larger depth is nearer and 0 is the cleared
    /// far value (no sample). Owners are combined with depth, never alone.
    struct ShadowDepthLayers
    {
        float nearest_depth = 0.0f;
        ShadowOwnerId nearest_owner = kInvalidShadowOwnerId;
        float secondary_depth = 0.0f;
        ShadowOwnerId secondary_owner = kInvalidShadowOwnerId;
    };

    struct ShadowDepthCandidate
    {
        float depth = 0.0f;
        ShadowOwnerId owner = kInvalidShadowOwnerId;
    };

    enum class ShadowDepthValidity : uint8_t
    {
        Empty = 0,
        Valid = 1,
        Invalid = 2
    };

    struct ShadowDepthResolution
    {
        ShadowDepthValidity validity = ShadowDepthValidity::Invalid;
        float depth = 0.0f;
    };

    inline bool IsValidShadowSample(float depth, ShadowOwnerId owner) noexcept
    {
        return owner != kInvalidShadowOwnerId
            && hgl::math::IsFiniteValue(depth)
            && depth > 0.0f && depth <= 1.0f;
    }

    inline bool IsEmptyShadowLayer(float depth, ShadowOwnerId owner) noexcept
    {
        return owner == kInvalidShadowOwnerId && depth == 0.0f;
    }

    inline ShadowDepthValidity ValidateShadowDepthLayers(const ShadowDepthLayers &layers) noexcept
    {
        const bool nearest_empty = IsEmptyShadowLayer(layers.nearest_depth, layers.nearest_owner);
        const bool secondary_empty = IsEmptyShadowLayer(layers.secondary_depth, layers.secondary_owner);
        if (!nearest_empty && !IsValidShadowSample(layers.nearest_depth, layers.nearest_owner))
            return ShadowDepthValidity::Invalid;
        if (!secondary_empty
         && (!IsValidShadowSample(layers.secondary_depth, layers.secondary_owner)
          || layers.secondary_owner == layers.nearest_owner
          || nearest_empty
          || layers.secondary_depth > layers.nearest_depth))
            return ShadowDepthValidity::Invalid;
        if (nearest_empty)
            return ShadowDepthValidity::Empty;
        return ShadowDepthValidity::Valid;
    }

    /// Resolve one receiver sample. Only a valid nearest layer whose owner
    /// equals the receiver may be skipped. Invalid data is reported explicitly,
    /// never silently converted to lit.
    inline ShadowDepthResolution ResolveExcludedShadowDepth(const ShadowDepthLayers &layers,
                                                            const ShadowOwnerId receiver) noexcept
    {
        if (ValidateShadowDepthLayers(layers) == ShadowDepthValidity::Invalid)
            return { ShadowDepthValidity::Invalid, 0.0f };
        if (IsEmptyShadowLayer(layers.nearest_depth, layers.nearest_owner))
            return { ShadowDepthValidity::Empty, 0.0f };
        if (receiver == kInvalidShadowOwnerId || layers.nearest_owner != receiver)
            return { ShadowDepthValidity::Valid, layers.nearest_depth };
        if (IsEmptyShadowLayer(layers.secondary_depth, layers.secondary_owner))
            return { ShadowDepthValidity::Empty, 0.0f };
        return { ShadowDepthValidity::Valid, layers.secondary_depth };
    }

    /// Production E2 partition contract: ordinary casters stay in the existing
    /// scene depth target, while card proxies live in two owner-labelled layers.
    /// Only the receiver's own card layer is skipped; scene depth and other
    /// owners' card depths still occlude. Reversed-Z: larger depth is nearer.
    inline ShadowDepthResolution ResolveCombinedCardShadowDepth(
        float scene_depth,
        const ShadowDepthLayers &card_layers,
        const ShadowOwnerId receiver) noexcept
    {
        if (!hgl::math::IsFiniteValue(scene_depth) || scene_depth < 0.0f || scene_depth > 1.0f)
            return { ShadowDepthValidity::Invalid, 0.0f };
        const ShadowDepthResolution cards = ResolveExcludedShadowDepth(card_layers, receiver);
        if (cards.validity == ShadowDepthValidity::Invalid)
            return { ShadowDepthValidity::Invalid, 0.0f };
        if (scene_depth == 0.0f && cards.validity == ShadowDepthValidity::Empty)
            return { ShadowDepthValidity::Empty, 0.0f };
        const float card_depth = cards.validity == ShadowDepthValidity::Valid ? cards.depth : 0.0f;
        return { ShadowDepthValidity::Valid, scene_depth > card_depth ? scene_depth : card_depth };
    }

    /// Reference insertion for two nearest valid samples with distinct owners.
    /// Reversed-Z: replace only with a larger (nearer) depth. Rasterized GPU
    /// fragments are unordered, so production must not assume insertion order.
    inline bool InsertShadowLayerCandidate(ShadowDepthLayers &layers,
                                           const ShadowDepthCandidate candidate) noexcept
    {
        if (!IsValidShadowSample(candidate.depth, candidate.owner))
            return false;

        if (IsEmptyShadowLayer(layers.nearest_depth, layers.nearest_owner))
        {
            layers.nearest_depth = candidate.depth;
            layers.nearest_owner = candidate.owner;
            return true;
        }

        if (layers.nearest_owner == candidate.owner)
        {
            if (candidate.depth <= layers.nearest_depth)
                return false;
            layers.nearest_depth = candidate.depth;
            return true;
        }

        if (candidate.depth > layers.nearest_depth)
        {
            layers.secondary_depth = layers.nearest_depth;
            layers.secondary_owner = layers.nearest_owner;
            layers.nearest_depth = candidate.depth;
            layers.nearest_owner = candidate.owner;
            return true;
        }

        if (IsEmptyShadowLayer(layers.secondary_depth, layers.secondary_owner)
         || candidate.depth > layers.secondary_depth)
        {
            layers.secondary_depth = candidate.depth;
            layers.secondary_owner = candidate.owner;
            return true;
        }
        return false;
    }
}
