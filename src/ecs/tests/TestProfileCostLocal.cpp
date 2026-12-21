#include <hgl/core/ProfileRecorder.h>
#include <hgl/core/ProfileBenchmarkStats.h>
#include <hgl/time/Time.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    constexpr uint32 kWorkIters = 100000u;
    constexpr uint32 kWarmup = 30u;
    constexpr uint32 kSamples = 300u;
    constexpr uint32 kRounds = 5u;

    struct VariantSpec
    {
        const char *name;
        ProfilePolicy policy;
        uint32 spans;
        uint32 values;
        bool present;
    };

    ProfilePolicy MakePolicy(const uint32 cpu_spans, const uint32 gpu_spans, const uint32 values)
    {
        ProfilePolicy p;
        p.level = cpu_spans ? ProfileLevel::Detailed : ProfileLevel::Off;
        p.budget.max_cpu_spans_per_frame = cpu_spans;
        p.budget.max_gpu_spans_per_frame = gpu_spans;
        p.budget.max_values_per_frame = values;
        p.budget.max_pending_frames = 4;
        p.budget.max_history_frames = 8;
        return p;
    }

    uint64 NowNs()
    {
        return static_cast<uint64>(GetMonotonicSec() * 1.0e9);
    }

    void Workload(volatile uint64 &sink)
    {
        uint64 v = sink + 1u;
        for (uint32 i = 0; i < kWorkIters; ++i)
            v = (v * 1664525u) + 1013904223u;
        sink = v;
    }

    void RunVariant(const VariantSpec &spec, ValueArray<double> &out, volatile uint64 &sink)
    {
        ProfileRegistry registry(8);
        const MetricID root = registry.Register({"CPU.Frame", MetricKind::Duration,
                                                  MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        const MetricID work = registry.Register({"CPU.Work", MetricKind::Duration,
                                                  MetricUnit::Nanoseconds, MetricAggregate::Sum}).id;
        const MetricID count = registry.Register({"Work.Items", MetricKind::Counter,
                                                   MetricUnit::Count, MetricAggregate::Sum}).id;
        const MetricID mem = registry.Register({"Mem.Bytes", MetricKind::Gauge,
                                                 MetricUnit::Bytes, MetricAggregate::Last}).id;
        registry.Freeze();

        ProfileFrameRecorder recorder;
        uint64 frame = 1u;
        for (uint32 round = 0; round < kWarmup + kSamples; ++round)
        {
            const uint64 begin = NowNs();
            Workload(sink);
            if (!spec.policy.IsDisabled())
            {
                recorder.ResetForNextFrame();
                const FrameKey key{1, ++frame};
                if (!recorder.BeginFrame(key, spec.policy, registry, 1u))
                    continue;
                SpanContext ctx;
                ctx.module_id = 1;
                ctx.element_type = 1;
                ctx.stage_id = 1;
                const SpanHandle r = recorder.BeginSpan(root, ctx, 0u);
                if (r.IsValid())
                {
                    ctx.parent = r.id;
                    for (uint32 s = 0; s < spec.spans; ++s)
                    {
                        const SpanHandle h = recorder.BeginSpan(work, ctx, s);
                        if (h.IsValid())
                            recorder.EndSpan(h, s + 1u);
                    }
                    recorder.EndSpan(r, spec.spans + 2u);
                }
                for (uint32 v = 0; v < spec.values; ++v)
                    recorder.RecordValue((v & 1u) ? mem : count, 128u + v, ctx);
                recorder.Seal();
            }
            if (spec.present && (round % 30u) == 0u)
            {
                AnsiString scratch = "FRAME " + AnsiString::numberOf(frame) +
                                     "  cpu=0.125  work=" + AnsiString::numberOf(spec.spans) +
                                     "  resident=4096";
                sink += static_cast<uint64>(static_cast<unsigned char>(scratch.c_str()[0]));
            }
            const uint64 end = NowNs();
            if (round >= kWarmup && end >= begin)
                out.Add(static_cast<double>(end - begin));
        }
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestProfileCostLocal"));

    VariantSpec variants[5] = {
        {"Off",       MakePolicy(0u, 0u, 0u),   0u,  0u, false},
        {"CPU",       MakePolicy(8u, 0u, 4u),   4u,  2u, false},
        {"CPU+Budget",MakePolicy(8u, 8u, 4u),   4u,  2u, false},
        {"Detailed",  MakePolicy(32u, 8u, 16u), 16u, 8u, false},
        {"Format",    MakePolicy(8u, 0u, 4u),   4u,  2u, true}
    };

    ValueArray<double> samples[5];
    volatile uint64 sink = 7u;
    for (uint32 r = 0; r < kRounds; ++r)
    {
        for (uint32 i = 0; i < 5u; ++i)
        {
            const uint32 idx = (r & 1u) ? (4u - i) : i;
            RunVariant(variants[idx], samples[idx], sink);
        }
    }

    bool ok = true;
    double medians[5] = {};
    for (uint32 i = 0; i < 5u; ++i)
    {
        ValueArray<double> sorted = samples[i];
        SortBenchmarkValues(sorted);
        medians[i] = BenchmarkPercentile(sorted, 0.5);
        const double p95 = BenchmarkPercentile(sorted, 0.95);
        GLogInfo(u8"[ProfileCost] %-8s n=%d median=%.1f ns p95=%.1f ns",
                 variants[i].name, sorted.GetCount(), medians[i], p95);
        ok &= sorted.GetCount() == static_cast<int>(kSamples * kRounds);
        ok &= medians[i] > 0.0;
    }

    if (medians[0] <= 0.0)
        ok = false;
    const double overhead_pct = (medians[1] - medians[0]) * 100.0 / medians[0];
    GLogInfo(u8"[ProfileCost] CPU overhead vs Off: %.2f%% (no subtraction applied)", overhead_pct);
    if (!ok)
    {
        GLogError(u8"[ProfileCost] invalid local samples");
        return 1;
    }
    return 0;
}
