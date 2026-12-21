#include <hgl/vk/VKQueryProfiler.h>
#include <hgl/log/Log.h>

using namespace hgl::vk;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestQueryScope: %s", what);
        return ok;
    }

    class ScopeProfiler : public GpuQueryProfiler
    {
    public:
        uint32_t resets = 0;
        uint32_t writes = 0;
        uint32_t last_query = 0;
        bool last_end = false;

        ScopeProfiler() : GpuQueryProfiler() {}
        ~ScopeProfiler() override {}
    protected:
        bool IsScopePoolAvailable() const override { return true; }
        void CmdResetScopeQueries(VkCommandBuffer, uint32_t, uint32_t) override { ++resets; }
        void CmdWriteScopeTimestamp(VkCommandBuffer, uint32_t query, bool end) override
        {
            ++writes;
            last_query = query + (end ? 1u : 0u);
            last_end = end;
        }
    };
}

int main()
{
    ScopeProfiler profiler;
    const VkCommandBuffer cb = reinterpret_cast<VkCommandBuffer>(0x10);
    const VkCommandBuffer other = reinterpret_cast<VkCommandBuffer>(0x20);
    bool ok = Check(!profiler.BeginGpuScope(cb, 1).IsValid(), "scope requires explicit frame partition reset");
    ok &= Check(profiler.BeginScopeRecording(cb),
                "scope recording resets its own partition once");
    const auto outer = profiler.BeginGpuScope(cb, 7, 99);
    const auto inner = profiler.BeginGpuScope(cb, 8, 100);
    ok &= Check(outer.IsValid() && inner.IsValid() && outer.scope == 0 && inner.scope == 1 &&
                !(outer.generation == inner.generation && outer.scope == inner.scope),
                "nested scopes receive distinct slot/generation handles");
    ok &= Check(!profiler.BeginGpuScope(other, 9).IsValid(), "different command buffer cannot use reset CB");
    ok &= Check(!profiler.EndGpuScope(outer, other), "wrong CB cannot close outer scope");
    ok &= Check(profiler.EndGpuScope(inner, cb) && !profiler.EndGpuScope(inner, cb),
                "inner scope closes once without affecting outer");
    ok &= Check(profiler.EndGpuScope(outer, cb), "outer scope closes after inner");
    ok &= Check(profiler.writes == 4 && profiler.last_query == ScopeTimestampIndex(0, 0) + 1,
                "begin/end timestamps are written at the paired query indices");
    return ok ? 0 : 1;
}
