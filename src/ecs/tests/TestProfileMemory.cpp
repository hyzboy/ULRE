#include <hgl/core/ProfileMemoryMetrics.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileMemory: %s", what);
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
    ProfileRegistry registry(16);
    const MemoryMetricIDs ids = RegisterMemoryMetrics(registry);
    registry.Freeze();
    MemorySample sample;
    sample.source_generation = 4;
    sample.logical_bytes = 100;
    sample.gpu_allocated_bytes = 256;
    sample.pool_capacity_bytes = 512;
    sample.private_bytes = 0; // not supported by this platform
    sample.observed_peak_bytes = 400;
    sample.alloc_requests = 3;
    sample.alloc_failures = 1;
    sample.recycle_hits = 2;
    sample.sample_interval_ns = 5000000;
    sample.supported_mask = (1u << static_cast<uint32>(MemoryField::Logical)) |
                            (1u << static_cast<uint32>(MemoryField::GpuAllocated)) |
                            (1u << static_cast<uint32>(MemoryField::PoolCapacity)) |
                            (1u << static_cast<uint32>(MemoryField::Peak));

    ProfileFrameRecorder recorder;
    bool ok = Check(recorder.BeginFrame({1, 1}, MakePolicy(), registry, 1), "memory frame begins");
    MemoryProfileResult fields[5]{};
    for (int i = 0; i < 5; ++i)
        fields[i].status.state = SampleState::Pending;
    ok &= Check(SampleMemoryMetrics(sample, ids, recorder, fields, 5), "memory sample emitted");
    bool private_unsupported = false, logical_complete = false, interval_recorded = false;
    for (int i = 0; i < recorder.GetValueCount(); ++i)
    {
        const ProfileValue *v = recorder.GetValue(i);
        if (v->metric == ids.private_bytes && v->status.state == SampleState::Unsupported &&
            v->status.reason == SampleReason::UnsupportedSource)
            private_unsupported = true;
        if (v->metric == ids.logical_bytes && v->status.state == SampleState::Complete && v->value == 100)
            logical_complete = true;
        if (v->metric == ids.sample_interval_ns && v->value == 5000000)
            interval_recorded = true;
    }
    ok &= Check(private_unsupported && logical_complete && interval_recorded,
                "unsupported platform memory is explicit and sampling interval is recorded");
    ok &= Check(fields[0].field == MemoryField::Logical && fields[0].status.state == SampleState::Complete &&
                fields[2].field == MemoryField::Private && fields[2].status.state == SampleState::Unsupported,
                "per-field capability status remains attached to the field");
    return ok ? 0 : 1;
}
