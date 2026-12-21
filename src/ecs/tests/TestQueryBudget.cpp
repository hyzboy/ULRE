#include <hgl/render/vulkan/VKQueryBudget.h>
#include <hgl/log/Log.h>

using namespace hgl::render::vulkan;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestQueryBudget: %s", what);
        return ok;
    }
}

int main()
{
    bool ok = Check(kTotalPassQueries == kQueryFrameSlots * kQueryPassesPerFrame * 2u &&
                    kTotalScopeQueries == kQueryFrameSlots * kQueryScopesPerFrame * 2u,
                    "pass and scope partitions are disjoint frame-slot budgets");
    for (uint32_t slot = 0; slot < kQueryFrameSlots; ++slot)
    {
        const QueryResetRange pass = PassResetRange(slot);
        const QueryResetRange scope = ScopeResetRange(slot);
        ok &= Check(pass.IsValid() && scope.IsValid() &&
                    pass.first + pass.count <= kTotalPassQueries &&
                    scope.first + scope.count <= kTotalScopeQueries,
                    "reset range stays inside its pool");
        ok &= Check(PassTimestampIndex(slot, 0, 0) >= pass.first &&
                    PassTimestampIndex(slot, kQueryPassesPerFrame - 1, 1) < pass.first + pass.count &&
                    ScopeTimestampIndex(slot, 0) >= scope.first &&
                    ScopeTimestampIndex(slot, kQueryScopesPerFrame - 1) + 1 < scope.first + scope.count,
                    "timestamp indices stay inside their frame-slot reset range");
        if (slot)
            ok &= Check(PassResetRange(slot - 1).first + PassResetRange(slot - 1).count == pass.first &&
                        ScopeResetRange(slot - 1).first + ScopeResetRange(slot - 1).count == scope.first,
                        "adjacent frame-slot partitions do not overlap");
    }
    const QueryResetRange invalid = PassResetRange(kQueryFrameSlots);
    ok &= Check(!invalid.IsValid() && !ScopeResetRange(kQueryFrameSlots).IsValid(),
                "invalid frame slot has no reset range");
    return ok ? 0 : 1;
}
