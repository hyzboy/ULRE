#include <hgl/render/vulkan/ProfileResourceUseAdapter.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileResourceUse: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 4;
        policy.budget.max_values_per_frame = 64;
        policy.budget.max_pending_frames = 1;
        policy.budget.max_history_frames = 1;
        return policy;
    }
}

int main()
{
    ProfileRegistry registry(20);
    const ResourceUseMetricIDs ids = RegisterResourceUseMetrics(registry);
    registry.Freeze();
    ResourceUseProfileAdapter adapter;
    ::hgl::render::vulkan::ResourceUseSetReport report;
    report.owner_id = 9;
    report.owner_generation = 3;
    report.uses_active = 2;
    report.uses_acquired = 2;
    report.requests = 2;
    report.peak_active = 2;
    report.index_register_calls = 1;
    ProfileFrameRecorder first;
    bool ok = Check(first.BeginFrame({1, 1}, MakePolicy(), registry, 1), "first use frame begins");
    ok &= Check(adapter.Sample(report, first, ids), "first report captures baseline");
    first.Seal();

    report.uses_active = 4;
    report.uses_acquired = 5;
    report.uses_released = 1;
    report.requests = 7;
    report.hold_reused = 2;
    report.rollbacks = 1;
    report.index_register_calls = 3;
    report.index_register_failed = 1;
    report.submits_bound = 2;
    report.submits_live = 1;
    report.peak_active = 4;
    ProfileFrameRecorder second;
    if (!second.BeginFrame({1, 2}, MakePolicy(), registry, 1))
        return Check(false, "second use frame begins");
    ok &= Check(adapter.Sample(report, second, ids), "second report yields deltas");
    for (int i = 0; i < second.GetValueCount(); ++i)
    {
        const ProfileValue *v = second.GetValue(i);
        if (v->metric == ids.acquired) ok &= Check(v->value == 3, "acquired delta is 3");
        if (v->metric == ids.requests) ok &= Check(v->value == 5, "request delta is 5");
        if (v->metric == ids.rejected) ok &= Check(v->value == 0, "absent rejections remain real zero");
        if (v->metric == ids.active) ok &= Check(v->value == 4, "active is a gauge, not a delta");
        if (v->metric == ids.peak) ok &= Check(v->value == 4, "peak is a high-water value");
    }
    second.Seal();

    report.owner_generation = 4;
    report.uses_active = 0;
    ProfileFrameRecorder reset;
    if (!reset.BeginFrame({1, 3}, MakePolicy(), registry, 1))
        return Check(false, "reset use frame begins");
    ok &= Check(!adapter.Sample(report, reset, ids), "new owner generation invalidates deltas");
    bool saw_reset = false;
    for (int i = 0; i < reset.GetValueCount(); ++i)
        if (reset.GetValue(i)->status.state == SampleState::Dropped &&
            reset.GetValue(i)->status.reason == SampleReason::Reset)
            saw_reset = true;
    ok &= Check(saw_reset, "reset carries explicit Reset status");
    return ok ? 0 : 1;
}
