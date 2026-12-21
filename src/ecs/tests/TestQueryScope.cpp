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
        bool CheckSlotComplete(uint32_t slot) { return SlotCompleteForTest(slot); }
    protected:
        bool IsScopePoolAvailable() const override { return true; }
        void CmdResetScopeQueries(VkCommandBuffer, uint32_t, uint32_t) override { ++resets; }
        void CmdWriteScopeTimestamp(VkCommandBuffer, uint32_t query, bool end) override
        {
            ++writes;
            last_query = query + (end ? 1u : 0u);
            last_end = end;
        }
        bool IsSubmissionComplete(Queue *, const GpuSubmissionToken &token, uint64_t) override
        {
            return token.IsValid();
        }
    };

    GpuSubmissionToken MakeToken(uint64_t serial)
    {
        GpuSubmissionToken token;
        token.queue_instance = 1;
        token.device_generation = 1;
        token.submit_serial = serial;
        token.submitted = 1;
        return token;
    }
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

    ScopeProfiler bound;
    if (!bound.BeginScopeRecording(cb))
        return Check(false, "bound scope partition resets");
    const auto bound_scope = bound.BeginGpuScope(cb, 11, 5);
    bound.EndGpuScope(bound_scope, cb);
    const GpuSubmissionToken token1 = MakeToken(1);
    const GpuSubmissionToken token2 = MakeToken(2);
    bound.CommandBufferSubmitted(cb, nullptr, token1);
    bound.FrameSubmitted(nullptr, token1);
    ok &= Check(bound.CheckSlotComplete(0) && !bound.CheckSlotComplete(1),
                "scope submission binds the real token and advances the frame slot");
    ScopeProfiler conflict;
    if (!conflict.BeginScopeRecording(cb))
        return Check(false, "conflict scope partition resets");
    const auto conflict_scope = conflict.BeginGpuScope(cb, 12, 6);
    conflict.EndGpuScope(conflict_scope, cb);
    conflict.CommandBufferSubmitted(cb, nullptr, token1);
    conflict.CommandBufferSubmitted(cb, nullptr, token2);
    conflict.FrameSubmitted(nullptr, token1);
    ok &= Check(!conflict.CheckSlotComplete(0),
                "ambiguous replay keeps the first token and blocks completion proof");

    ScopeProfiler cancel;
    if (!cancel.BeginScopeRecording(cb) || !cancel.BeginGpuScope(cb, 13).IsValid())
        return Check(false, "cancel recording setup");
    ok &= Check(cancel.CancelUnsubmittedRecording() &&
                !cancel.BeginGpuScope(cb, 14).IsValid(),
                "proven unsubmitted recording can be cancelled and requires a fresh reset");
    if (!cancel.BeginScopeRecording(cb) || !cancel.BeginGpuScope(cb, 15).IsValid())
        return Check(false, "quarantine recording setup");
    cancel.CommandBufferSubmitted(cb, nullptr, token1);
    ok &= Check(!cancel.CancelUnsubmittedRecording(),
                "submitted recording cannot be released as cancellation");

    ScopeProfiler drain;
    if (!drain.BeginScopeRecording(cb))
        return Check(false, "drain setup");
    const auto drain_scope = drain.BeginGpuScope(cb, 17);
    drain.EndGpuScope(drain_scope, cb);
    drain.CommandBufferSubmitted(cb, nullptr, token1);
    drain.SetEnabled(false);
    drain.FrameSubmitted(nullptr, token1);
    ok &= Check(drain.GetFifoCount() == 1, "disabling sampling still enqueues recorded work for retirement");
    return ok ? 0 : 1;
}
