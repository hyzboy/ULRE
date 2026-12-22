#pragma once

#include <cstddef>
#include <cstdint>

namespace ulre_example
{
    struct FrameDigest
    {
        uint32_t    width                 = 0;
        uint32_t    height                = 0;
        size_t      bytes                 = 0;
        uint32_t    distinct_byte_values  = 0;      ///< 期望侧 = **下限**（不空转守卫）
        uint64_t    fnv1a64               = 0;
        const char *format_name           = "unknown";
        float       mean_luma             = 0.0f;   ///< 平均相对亮度（Rec.709，0..1）
        float       max_luma              = 0.0f;   ///< 最大相对亮度（0..1）
    };

    #if defined(NDEBUG)
    inline constexpr bool kFrameDigestPinPixels = false;
    #else
    inline constexpr bool kFrameDigestPinPixels = true;
    #endif
}
