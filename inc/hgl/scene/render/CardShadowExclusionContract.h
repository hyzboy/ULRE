#pragma once

#include<hgl/math/NumericValidity.h>
#include<cstdint>

namespace hgl::scene::render
{
    using ShadowOwnerId = uint64_t;
    constexpr ShadowOwnerId kInvalidShadowOwnerId = 0u;

    /// Two nearest depth layers with distinct non-zero caster owners.
    /// No secondary depth is required when all candidates share one owner.
    struct ShadowDepthLayers
    {
        float nearest_depth = 1.0f;
        ShadowOwnerId nearest_owner = kInvalidShadowOwnerId;
        float secondary_depth = 1.0f;
        ShadowOwnerId secondary_owner = kInvalidShadowOwnerId;

        bool nearest_valid() const noexcept
        {
            return nearest_owner != kInvalidShadowOwnerId
                && hgl::math::IsFiniteValue(nearest_depth)
                && nearest_depth >= 0.0f && nearest_depth <= 1.0f;
        }

        bool secondary_valid() const noexcept
        {
            return secondary_owner != kInvalidShadowOwnerId
                && secondary_owner != nearest_owner
                && hgl::math::IsFiniteValue(secondary_depth)
                && secondary_depth >= 0.0f && secondary_depth <= 1.0f
                && (!nearest_valid() || secondary_depth >= nearest_depth);
        }
    };

    struct ShadowDepthCandidate
    {
        float depth = 1.0f;
        ShadowOwnerId owner = kInvalidShadowOwnerId;
    };

    /// Resolve the depth used by one receiver. Only a valid nearest layer whose
    /// owner equals the receiver may be skipped. Invalid input fails closed to lit.
    inline float ResolveExcludedShadowDepth(const ShadowDepthLayers &layers,
                                            const ShadowOwnerId receiver) noexcept
    {
        if (!layers.nearest_valid())
            return 1.0f;
        if (receiver == kInvalidShadowOwnerId || layers.nearest_owner != receiver)
            return layers.nearest_depth;
        return layers.secondary_valid() && layers.secondary_owner != receiver
             ? layers.secondary_depth
             : 1.0f;
    }

    /// Reference insertion for the validated distinct-owner layering contract.
    /// Production rendering must preserve the same ordering without assuming
    /// that rasterized fragments arrive in depth order.
    inline bool InsertShadowLayerCandidate(ShadowDepthLayers &layers,
                                           const ShadowDepthCandidate candidate) noexcept
    {
        if (candidate.owner == kInvalidShadowOwnerId
         || !hgl::math::IsFiniteValue(candidate.depth)
         || candidate.depth < 0.0f || candidate.depth > 1.0f)
            return false;

        if (!layers.nearest_valid())
        {
            layers.nearest_depth = candidate.depth;
            layers.nearest_owner = candidate.owner;
            return true;
        }

        if (layers.nearest_owner == candidate.owner)
        {
            if (candidate.depth >= layers.nearest_depth)
                return false;
            layers.nearest_depth = candidate.depth;
            return true;
        }

        if (candidate.depth < layers.nearest_depth)
        {
            layers.secondary_depth = layers.nearest_depth;
            layers.secondary_owner = layers.nearest_owner;
            layers.nearest_depth = candidate.depth;
            layers.nearest_owner = candidate.owner;
            return true;
        }

        if (!layers.secondary_valid() || candidate.depth < layers.secondary_depth)
        {
            layers.secondary_depth = candidate.depth;
            layers.secondary_owner = candidate.owner;
            return true;
        }
        return false;
    }
}
