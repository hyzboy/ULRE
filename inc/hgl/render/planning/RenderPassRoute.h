#pragma once

#include <cstdint>

namespace hgl::ecs
{
    /// Explicit pass route. Attachment count alone does not identify a pass.
    enum class RenderPassRoute : uint8_t
    {
        Color = 0,
        ShadowMap = 1,
        CardShadowLayer1 = 2,
        CardShadowLayer2 = 3,
        GenericShadow = 4
    };
}
