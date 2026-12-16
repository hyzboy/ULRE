#pragma once

#include<hgl/core/ResourceHandle.h>
#include<hgl/math/NumericValidity.h>
#include<hgl/scene/render/CardShadowExclusionContract.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/sync/Atomic.h>
#include<limits>

namespace hgl::scene::render
{
    struct CardShadowOwnerIdAllocator
    {
        static ShadowOwnerId Allocate() noexcept
        {
            // One process-wide monotonic 63-bit namespace. Never reuse retired IDs.
            static hgl::atom<uint64_t> next{1u};
            const uint64_t raw = next.fetch_add(1u);
            const uint64_t masked = raw & ((uint64_t(1) << 63u) - 1u);
            return masked != 0u ? masked : kInvalidShadowOwnerId;
        }
    };

    /// Entity owner IDs occupy the high-bit namespace; generation zero or
    /// overflowing 31 bits has no valid mapping instead of aliasing.
    inline ShadowOwnerId MakeShadowOwnerIdFromEntity(const hgl::ecs::EntityID id) noexcept
    {
        if (!id.IsValid() || id.generation == 0u || id.generation > 0x7FFFFFFFu)
            return kInvalidShadowOwnerId;
        return (uint64_t(1) << 63u)
             | (uint64_t(id.generation) << 32u)
             | uint64_t(id.index);
    }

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
        bool exclude_self = true;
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
        MissingTexture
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
