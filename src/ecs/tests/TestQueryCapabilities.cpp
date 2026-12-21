#include <hgl/render/vulkan/VKQueryCapabilities.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::render::vulkan;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestQueryCapabilities: %s", what);
        return ok;
    }
}

int main()
{
    GpuTimestampCapabilities caps{64, 2.0};
    uint64 ns = 0;
    bool ok = Check(IsGpuTimestampCapabilityUsable(caps), "64-bit timestamp capability is usable");
    ok &= Check(ConvertGpuTimestampDelta(10, 20, caps, ns) && ns == 20,
                "monotonic interval scales by timestampPeriod");
    ok &= Check(ConvertGpuTimestampDelta(17, 17, caps, ns) && ns == 0,
                "zero-length GPU interval is complete, not missing");
    ok &= Check(!ConvertGpuTimestampDelta(20, 10, {64, 2.0}, ns),
                "64-bit backwards interval is rejected");
    ok &= Check(ConvertGpuTimestampDelta(0xFFFFFFF0u, 0x10u, {32, 2.0}, ns) && ns == 64,
                "one wrap in a 32-bit counter is converted explicitly");
    ok &= Check(!ConvertGpuTimestampDelta(0xFFFFFFF0u, 0x10u, {31, 2.0}, ns),
                "values outside the declared valid-bit window are rejected");
    ok &= Check(!ConvertGpuTimestampDelta(0, 1, {0, 2.0}, ns) &&
                !ConvertGpuTimestampDelta(0, 1, {65, 2.0}, ns) &&
                !ConvertGpuTimestampDelta(0, 1, {64, -1.0}, ns) &&
                !ConvertGpuTimestampDelta(0, 1, {64, 0.0}, ns),
                "unsupported bit widths and invalid periods fail closed");
    ok &= Check(!ConvertGpuTimestampDelta(0, UINT64_MAX, {64, 2.0}, ns),
                "unit conversion overflow is rejected instead of wrapping");
    ok &= Check(QueueFamilyTimestampUsable(32, 1) && !QueueFamilyTimestampUsable(0, 1) &&
                !QueueFamilyTimestampUsable(32, 0),
                "queue family must have timestamp bits and a usable queue");
    return ok ? 0 : 1;
}
