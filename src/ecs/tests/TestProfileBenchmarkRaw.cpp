#include <hgl/core/ProfileBenchmarkRaw.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileBenchmarkRaw: %s", what);
        return ok;
    }

    class Sink : public IBenchmarkRawSink
    {
    public:
        uint64_t samples = 0;
        uint64_t segments = 0;
        bool fail = false;
        bool WriteHeader(const BenchmarkRawHeader &) override { return !fail; }
        bool FlushHeader() override { return !fail; }
        bool BeginSegment(const BenchmarkRawSegment &) override { ++segments; return !fail; }
        bool WriteSample(const BenchmarkRawSegment &, const BenchmarkSample &) override
        {
            if (fail) return false;
            ++samples;
            return true;
        }
        bool EndSegment(const BenchmarkRawSegment &) override { return !fail; }
        bool Flush() override { return !fail; }
    };

    BenchmarkSample Sample(uint32_t index, FrameKey key, uint64_t revision = 1)
    {
        BenchmarkSample s;
        s.segment_frame = index;
        s.frame_key = key;
        s.wall_ns = 1000 + index;
        s.status = {SampleState::Complete, SampleReason::None};
        s.source_revision = revision;
        return s;
    }
}

int main()
{
    Sink sink;
    BenchmarkRawLogger logger(&sink);
    BenchmarkEnvironment env;
    env.profile.level = ProfileLevel::Benchmark;
    env.profile.budget.max_cpu_spans_per_frame = 1;
    env.profile.budget.max_values_per_frame = 1;
    env.profile.budget.max_pending_frames = 1;
    env.profile.budget.max_history_frames = 1;
    BenchmarkRawHeader header;
    header.run_id = 9;
    header.environment = env;
    header.scenario.name = "synthetic";
    header.protocol.abba_blocks = 1;
    bool ok = Check(logger.BeginRun(header), "raw header is written before samples");
    BenchmarkRawSegment seg;
    seg.run_id = 9;
    seg.expected_frames = 3;
    ok &= Check(logger.BeginSegment(seg), "segment begins");
    ok &= Check(logger.Append(Sample(0, {1, 1})) && logger.Append(Sample(1, {1, 2})) &&
                logger.Append(Sample(2, {1, 3})), "ordered complete samples are written");
    ok &= Check(!logger.Append(Sample(2, {1, 3}, 2)) && logger.Stats().duplicate == 1,
                "duplicate final frame revision is not written twice");
    seg.declared_frames = 3;
    ok &= Check(logger.EndSegment(seg) && sink.samples == 3 && logger.Stats().written == 3,
                "segment closes with exactly the declared samples");
    BenchmarkRawSegment gap;
    gap.run_id = 9;
    gap.expected_frames = 3;
    ok &= Check(logger.BeginSegment(gap), "gap segment begins");
    ok &= Check(logger.Append(Sample(0, {1, 4})) && !logger.Append(Sample(2, {1, 6})) &&
                logger.Stats().gaps == 1 && logger.Stats().out_of_order == 1,
                "frame sequence gaps are explicit and never filled with fabricated samples");
    sink.fail = true;
    ok &= Check(!logger.Flush() && logger.Stats().flush_failed,
                "sink failure is surfaced rather than reported as a complete capture");
    return ok ? 0 : 1;
}
