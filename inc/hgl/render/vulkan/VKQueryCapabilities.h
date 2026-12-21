#pragma once

#include <hgl/type/DataType.h>
#include <cmath>

namespace hgl::render::vulkan
{
    struct GpuTimestampCapabilities
    {
        uint32 valid_bits = 0;
        double period_ns = 0.0;
    };

    inline bool IsGpuTimestampCapabilityUsable(const GpuTimestampCapabilities &caps)
    {
        return caps.valid_bits >= 1 && caps.valid_bits <= 64 &&
               std::isfinite(caps.period_ns) && caps.period_ns > 0.0;
    }

    // Converts a single timestamp interval. For a counter with fewer than 64 valid bits,
    // only one wrap window is unambiguous; more than one wrap is rejected.
    inline bool ConvertGpuTimestampDelta(uint64 begin, uint64 end, const GpuTimestampCapabilities &caps,
                                         uint64 &out_ns)
    {
        out_ns = 0;
        if (!IsGpuTimestampCapabilityUsable(caps))
            return false;
        uint64 delta = 0;
        if (end >= begin)
        {
            delta = end - begin;
        }
        else
        {
            if (caps.valid_bits == 64)
                return false;
            const uint64 modulus = uint64(1) << caps.valid_bits;
            if (begin >= modulus || end >= modulus)
                return false;
            delta = (modulus - begin) + end;
        }
        const long double ns = static_cast<long double>(delta) * static_cast<long double>(caps.period_ns);
        if (!std::isfinite(static_cast<double>(ns)) || ns < 0.0L ||
            ns > static_cast<long double>(UINT64_MAX))
            return false;
        out_ns = static_cast<uint64>(ns);
        return true;
    }

    // Returns the timestamp validity bits for a queue family. A graphics/compute/transfer
    // family with zero valid bits cannot execute timestamp writes.
    inline bool QueueFamilyTimestampUsable(uint32 valid_bits, uint32 queue_flags)
    {
        return valid_bits != 0 && queue_flags != 0;
    }
}
