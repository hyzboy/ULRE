#include <hgl/vk/VKQueryProfiler.h>
#include <hgl/log/Log.h>

using namespace hgl::vk;

namespace
{
    int g_fail_line = 0;
    bool CheckImpl(bool ok, const char *what, int line)
    {
        if (!ok)
        {
            GLogError(u8"TestQueryStateMachine: %s", what);
            g_fail_line = line;
        }
        return ok;
    }
#define Check(ok, what) CheckImpl((ok), (what), __LINE__)

    class FakeProfiler : public GpuQueryProfiler
    {
    public:
        uint64_t completed_serial = 0;
        bool scope_ready = true;
        FakeProfiler() : GpuQueryProfiler() {}
        ~FakeProfiler() override {}
        bool Writable(uint32_t slot) { return SlotWritableForTest(slot); }
    protected:
        bool IsScopePoolAvailable() const override { return true; }
        void CmdResetScopeQueries(VkCommandBuffer, uint32_t, uint32_t) override {}
        void CmdWriteScopeTimestamp(VkCommandBuffer, uint32_t, bool) override {}
        bool IsSubmissionComplete(Queue *, const GpuSubmissionToken &token, uint64_t) override
        {
            return token.IsValid() && token.submit_serial <= completed_serial;
        }
        VkResult ReadScopeTimestampResults(uint32_t, uint32_t count, uint64_t *buf) override
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                buf[i * 4 + 0] = 100;
                buf[i * 4 + 1] = 1;
                buf[i * 4 + 2] = 160;
                buf[i * 4 + 3] = scope_ready ? 1 : 0;
            }
            return scope_ready ? VK_SUCCESS : VK_NOT_READY;
        }
    };

    GpuSubmissionToken Token(uint64_t serial)
    {
        GpuSubmissionToken t;
        t.queue_instance = 1;
        t.device_generation = 1;
        t.submit_serial = serial;
        t.submitted = 1;
        return t;
    }
}

int main()
{
    const VkCommandBuffer cb = reinterpret_cast<VkCommandBuffer>(0x10);
    static FakeProfiler out_of_order;
    if (!out_of_order.BeginScopeRecording(cb))
        return Check(false, "out-of-order setup");
    const auto s1 = out_of_order.BeginGpuScope(cb, 1);
    out_of_order.EndGpuScope(s1, cb);
    out_of_order.CommandBufferSubmitted(cb, nullptr, Token(1));
    out_of_order.BeginLogicalFrame(1, 1);
    out_of_order.SealLogicalFrame(nullptr, Token(1), true);
    out_of_order.Collect();
    bool ok = Check(out_of_order.GetFifoCount() == 1 && !out_of_order.Writable(0),
                    "unfinished submission remains in flight and slot is not reused");
    out_of_order.completed_serial = 1;
    out_of_order.Collect();
    GpuQueryProfiler::FrameMetric metric;
    ok &= Check(out_of_order.GetFifoCount() == 0 && out_of_order.Writable(0) &&
                out_of_order.GetLatestFrameSnapshot(metric) && metric.scope_count == 1 &&
                metric.scopes[0].valid,
                "completed token releases slot and publishes the scope result");

    static FakeProfiler partial;
    partial.scope_ready = false;
    if (!partial.BeginScopeRecording(cb))
        return Check(false, "partial setup");
    const auto s2 = partial.BeginGpuScope(cb, 2);
    partial.EndGpuScope(s2, cb);
    partial.CommandBufferSubmitted(cb, nullptr, Token(1));
    partial.completed_serial = 1;
    partial.BeginLogicalFrame(1, 2);
    partial.SealLogicalFrame(nullptr, Token(1), true);
    for (int i = 0; i < 12 && partial.GetFifoCount() > 0; ++i)
        partial.Collect();
    GpuQueryProfiler::FrameMetric partial_metric;
    ok &= Check(partial.GetFifoCount() == 0 &&
                partial.GetLatestFrameSnapshot(partial_metric) && partial_metric.partial &&
                partial_metric.scope_count == 1 && !partial_metric.scopes[0].valid &&
                partial_metric.dropped_scope_count == 1,
                "unavailable scope result is published as partial and explicitly dropped");

    static FakeProfiler lost;
    lost.scope_ready = true;
    if (!lost.BeginScopeRecording(cb))
        return Check(false, "lost setup");
    const auto s3 = lost.BeginGpuScope(cb, 3);
    lost.EndGpuScope(s3, cb);
    lost.CommandBufferSubmitted(cb, nullptr, Token(1));
    lost.completed_serial = 0;
    lost.BeginLogicalFrame(1, 3);
    lost.SealLogicalFrame(nullptr, Token(1), true);
    for (int i = 0; i < 12 && lost.GetFifoCount() > 0; ++i)
        lost.Collect();
    ok &= Check(lost.GetFifoCount() == 0 && !lost.Writable(0),
                "unproven submission is logically retired but physical slot remains quarantined");
    lost.completed_serial = 1;
    lost.Collect();
    ok &= Check(lost.Writable(0), "later completion proof reclaims the quarantined physical slot");

    static FakeProfiler restart;
    if (!restart.BeginScopeRecording(cb))
        return Check(false, "restart setup");
    const auto s4 = restart.BeginGpuScope(cb, 4);
    restart.EndGpuScope(s4, cb);
    restart.CommandBufferSubmitted(cb, nullptr, Token(1));
    restart.completed_serial = 1;
    restart.BeginLogicalFrame(1, 4);
    restart.SealLogicalFrame(nullptr, Token(1), true);
    restart.SetEnabled(false);
    restart.Collect();
    restart.SetEnabled(true);
    ok &= Check(restart.GetFifoCount() == 0 && restart.Writable(0) && restart.BeginScopeRecording(cb),
                "stop/restart continues draining old work and resumes recording safely");
    return ok ? 0 : (g_fail_line % 190 + 2);
}
