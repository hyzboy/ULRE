#include <hgl/render/vulkan/VKQueryProfiler.h>
#include <hgl/log/Log.h>

using namespace hgl::render::vulkan;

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
        VkResult ReadScopeTimestampResults(uint32_t, uint32_t scope_count, uint64_t *buf) override
        {
            for (uint32_t i = 0; i < scope_count; ++i)
            {
                buf[i * 4 + 0] = 100;
                buf[i * 4 + 1] = 1;
                buf[i * 4 + 2] = 160;
                buf[i * 4 + 3] = 1;
            }
            return VK_SUCCESS;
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
    static ScopeProfiler profiler;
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

    static ScopeProfiler bound;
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
    static ScopeProfiler conflict;
    if (!conflict.BeginScopeRecording(cb))
        return Check(false, "conflict scope partition resets");
    const auto conflict_scope = conflict.BeginGpuScope(cb, 12, 6);
    conflict.EndGpuScope(conflict_scope, cb);
    conflict.CommandBufferSubmitted(cb, nullptr, token1);
    conflict.CommandBufferSubmitted(cb, nullptr, token2);
    conflict.FrameSubmitted(nullptr, token1);
    ok &= Check(!conflict.CheckSlotComplete(0),
                "ambiguous replay keeps the first token and blocks completion proof");

    static ScopeProfiler cancel;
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

    static ScopeProfiler drain;
    if (!drain.BeginScopeRecording(cb))
        return Check(false, "drain setup");
    const auto drain_scope = drain.BeginGpuScope(cb, 17);
    drain.EndGpuScope(drain_scope, cb);
    drain.CommandBufferSubmitted(cb, nullptr, token1);
    drain.SetEnabled(false);
    drain.FrameSubmitted(nullptr, token1);
    ok &= Check(drain.GetFifoCount() == 1, "disabling sampling still enqueues recorded work for retirement");
    drain.Collect();
    ok &= Check(drain.GetFifoCount() == 0, "disabled sampling continues to retire submitted queries");

    static ScopeProfiler readback;
    if (!readback.BeginScopeRecording(cb))
        return Check(false, "readback setup");
    const auto read_scope = readback.BeginGpuScope(cb, 77, 123);
    readback.EndGpuScope(read_scope, cb);
    readback.CommandBufferSubmitted(cb, nullptr, token1);
    readback.FrameSubmitted(nullptr, token1);
    readback.Collect();
    GpuQueryProfiler::FrameMetric metric;
    ok &= Check(readback.GetLatestFrameSnapshot(metric) && metric.scope_count == 1 &&
                metric.scopes[0].valid && metric.scopes[0].metric_id == 77 &&
                metric.scopes[0].correlation == 123 && !metric.partial &&
                metric.dropped_scope_count == 0 &&
                metric.scopes[0].gpu_ms > 0.000059 && metric.scopes[0].gpu_ms < 0.000061,
                "scope timestamps are read back by original metric and correlation");

    static ScopeProfiler keyed;
    ok &= Check(keyed.BeginLogicalFrame(5, 9) && !keyed.BeginLogicalFrame(5, 10),
                "explicit logical frame rejects nested identity");
    if (!keyed.BeginScopeRecording(cb))
        return Check(false, "keyed scope setup");
    const auto key_scope = keyed.BeginGpuScope(cb, 81, 4);
    keyed.EndGpuScope(key_scope, cb);
    keyed.CommandBufferSubmitted(cb, nullptr, token1);
    ok &= Check(keyed.SealLogicalFrame(nullptr, token1, true), "explicit keyed seal accepts real submission");
    keyed.Collect();
    GpuQueryProfiler::FrameMetric keyed_metric;
    ok &= Check(keyed.GetLatestFrameSnapshot(keyed_metric) && keyed_metric.profile_session == 5 &&
                keyed_metric.profile_frame == 9 && keyed_metric.scope_count == 1,
                "collected GPU result retains original logical frame key");
    ok &= Check(keyed.BeginLogicalFrame(5, 10) &&
                keyed.SealLogicalFrame(nullptr, GpuSubmissionToken{}, false),
                "empty logical frame without Present or commands seals");
    keyed.Collect();
    ok &= Check(keyed.GetLatestFrameSnapshot(keyed_metric) && keyed_metric.profile_session == 5 &&
                keyed_metric.profile_frame == 10 && keyed_metric.scope_count == 0 &&
                !keyed.SealLogicalFrame(nullptr, GpuSubmissionToken{}, false),
                "empty frame returns its key and cannot seal twice");
    ok &= Check(keyed.BeginLogicalFrame(5, 11) && keyed.AbortLogicalFrame() &&
                !keyed.AbortLogicalFrame(),
                "aborted logical frame clears identity exactly once");

    // Pass timestamps use the same valid-bit wrap conversion as inner scopes.
    GpuQueryProfiler::PassDesc pass_desc;
    pass_desc.name = "WrapPass";
    pass_desc.timestamp_valid_bits = 32;
    uint64_t wrap_ts[4] = {0xFFFFFFF0ull, 1ull, 0x10ull, 1ull};
    GpuQueryProfiler::FrameMetric wrap_metric;
    ok &= Check(GpuQueryProfiler::BuildFrameMetric(wrap_ts, nullptr, &pass_desc, 1u,
                                                    0u, nullptr, 2.0, 401u, wrap_metric, 64u) == 1u &&
                wrap_metric.pass_count == 1u && wrap_metric.dropped_pass_count == 0u &&
                wrap_metric.passes[0].gpu_ms > 0.000063 && wrap_metric.passes[0].gpu_ms < 0.000065,
                "32-bit pass timestamp wrap converts explicitly with per-pass valid bits");
    pass_desc.timestamp_valid_bits = 64;
    uint64_t backwards_ts[4] = {200ull, 1ull, 100ull, 1ull};
    ok &= Check(GpuQueryProfiler::BuildFrameMetric(backwards_ts, nullptr, &pass_desc, 1u,
                                                    0u, nullptr, 2.0, 402u, wrap_metric, 64u) == 0u &&
                wrap_metric.dropped_pass_count == 1u,
                "backwards 64-bit pass timestamps are dropped rather than wrapping");
    return ok ? 0 : 1;
}
