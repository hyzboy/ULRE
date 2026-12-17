#pragma once

#include<hgl/core/ResourceHandle.h>
#include<hgl/math/NumericValidity.h>
#include<hgl/scene/render/CardShadowExclusionContract.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/sync/Atomic.h>

namespace hgl::scene::render
{
    struct CardShadowOwnerIdAllocator
    {
        static constexpr uint64_t kMaxSingleOwnerId = (uint64_t(1) << 62u) - 1u;

        static ShadowOwnerId AllocateFrom(hgl::atom<uint64_t> &counter) noexcept
        {
            // One process-wide monotonic 62-bit namespace (bit 63=0, bit 62=0).
            // Never wrap or reuse retired IDs on overflow.
            uint64_t cur = counter.load();
            for (;;)
            {
                if (cur == 0u || cur > kMaxSingleOwnerId)
                    return kInvalidShadowOwnerId;
                if (counter.compare_exchange_weak(cur, cur + 1u))
                    return cur;
            }
        }

        static ShadowOwnerId Allocate() noexcept
        {
            static hgl::atom<uint64_t> next{1u};
            return AllocateFrom(next);
        }
    };

    /// GPU cull must use the same predicate: generation 0, generation above
    /// the 23-bit field, or a missing world domain (0) publishes no owner.
    inline bool IsValidShadowOwnerEntityGeneration(const uint32_t generation,
                                                   const uint8_t world_domain) noexcept
    {
        return generation != 0u && generation <= 0x7FFFFFu && world_domain != 0u;
    }

    /// Entity owner IDs occupy the bit-63 namespace with an 8-bit world domain
    /// and 23-bit generation so distinct worlds or wrapped generations never alias.
    inline ShadowOwnerId MakeShadowOwnerIdFromEntity(const hgl::ecs::EntityID id,
                                                     const uint8_t world_domain) noexcept
    {
        if (!id.IsValid() || !IsValidShadowOwnerEntityGeneration(id.generation, world_domain))
            return kInvalidShadowOwnerId;
        return (uint64_t(1) << 63u)
             | (uint64_t(world_domain) << 55u)
             | (uint64_t(id.generation) << 32u)
             | uint64_t(id.index);
    }

    /// Per-instance owner IDs occupy the bit-62 namespace (bit 63=0, bit 62=1)
    /// with a process-wide monotonic 62-bit sequence. Each call allocates a new
    /// identity for a logical instance; row indices are never part of the ID,
    /// so a cleared/reconfigured/reused row can never alias an older instance.
    struct CardShadowInstanceOwnerAllocator
    {
        static constexpr uint64_t kMaxInstanceSequence = (uint64_t(1) << 62u) - 1u;
        static constexpr ShadowOwnerId kInstanceStateBit = uint64_t(1) << 62u;

        static ShadowOwnerId AllocateFrom(hgl::atom<uint64_t> &counter) noexcept
        {
            uint64_t cur = counter.load();
            for (;;)
            {
                if (cur == 0u || cur > kMaxInstanceSequence)
                    return kInvalidShadowOwnerId;
                if (counter.compare_exchange_weak(cur, cur + 1u))
                    return kInstanceStateBit | cur;
            }
        }

        static ShadowOwnerId Allocate() noexcept
        {
            static hgl::atom<uint64_t> next{1u};
            return AllocateFrom(next);
        }
    };

    enum class CardShadowSelection : uint8_t
    {
        Inherit = 0,       ///< Existing behavior: cast shadow as body/disabled by cast_shadow.
        Body = 1,          ///< Explicit ordinary body shadow caster.
        Disabled = 2,      ///< Explicit no shadow caster, independent of body geometry.
        SunFacingCard = 3  ///< World-sized vertical-axis Alpha Test card shadow proxy.
    };

    struct CardShadowProxyConfig
    {
        CardShadowSelection selection = CardShadowSelection::Inherit;
        /// Request that the receiver whose stable owner equals this card
        /// caster's owner skips its own card layer. Meaningful only for
        /// SunFacingCard; Ignored for Inherit/Body/Disabled. Identity and
        /// receiver-capability failures are diagnosed on the render path.
        bool exclude_self = false;
        float anchor_local[3] = { 0.0f, 0.0f, 0.0f };
        float width = 0.0f;
        float height = 0.0f;
        float alpha_cutoff = 0.5f;
        hgl::TextureHandle texture{};
        uint32_t texture_layer = 0u;
    };

    enum class CardShadowProxyValidation : uint8_t
    {
        Ok = 0,
        InvalidSelection,
        InvalidAnchor,
        InvalidSize,
        InvalidAlphaCutoff,
        MissingTexture,
        UnsupportedSelfExclusion = MissingTexture + 1
    };

    inline CardShadowProxyValidation ValidateCardShadowProxyConfig(const CardShadowProxyConfig &config) noexcept
    {
        if (config.selection != CardShadowSelection::Inherit
         && config.selection != CardShadowSelection::Body
         && config.selection != CardShadowSelection::Disabled
         && config.selection != CardShadowSelection::SunFacingCard)
            return CardShadowProxyValidation::InvalidSelection;
        if (config.selection != CardShadowSelection::SunFacingCard)
            return CardShadowProxyValidation::Ok;
        if (!hgl::math::IsFiniteArray(config.anchor_local))
            return CardShadowProxyValidation::InvalidAnchor;
        if (!(config.width > 0.0f) || !(config.height > 0.0f)
         || !hgl::math::IsFiniteValue(config.width) || !hgl::math::IsFiniteValue(config.height))
            return CardShadowProxyValidation::InvalidSize;
        if (!(config.alpha_cutoff > 0.0f) || !(config.alpha_cutoff < 1.0f)
         || !hgl::math::IsFiniteValue(config.alpha_cutoff))
            return CardShadowProxyValidation::InvalidAlphaCutoff;
        if (!config.texture.IsValid() || !config.texture.IsKindOfTag())
            return CardShadowProxyValidation::MissingTexture;
        return CardShadowProxyValidation::Ok;
    }

    enum class CardShadowProjection : uint8_t
    {
        Disabled = 0,
        Body = 1,
        SunFacingCard = 2
    };

    struct CardShadowProjectionResolution
    {
        CardShadowProxyValidation validation = CardShadowProxyValidation::Ok;
        CardShadowProjection projection = CardShadowProjection::Disabled;
    };

    /// Resolve projection without guessing caster resources. cast_shadow remains
    /// the scene element's outer projection switch; a card selection replaces the
    /// body caster rather than adding a second one.
    inline CardShadowProjectionResolution ResolveCardShadowProjection(bool cast_shadow,
                                                                      const CardShadowProxyConfig &config) noexcept
    {
        const CardShadowProxyValidation validation = ValidateCardShadowProxyConfig(config);
        if (validation != CardShadowProxyValidation::Ok)
            return { validation, CardShadowProjection::Disabled };
        if (!cast_shadow || config.selection == CardShadowSelection::Disabled)
            return { CardShadowProxyValidation::Ok, CardShadowProjection::Disabled };
        if (config.selection == CardShadowSelection::SunFacingCard)
            return { CardShadowProxyValidation::Ok, CardShadowProjection::SunFacingCard };
        return { CardShadowProxyValidation::Ok, CardShadowProjection::Body };
    }
}
