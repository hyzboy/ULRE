#include <hgl/core/ProfileBenchmarkRaw.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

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
    hgl::logger::InitLogger(OS_TEXT("TestProfileBenchmarkRaw"));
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

    {
        Sink incomplete_sink;
        BenchmarkRawLogger incomplete(&incomplete_sink);
        header.protocol.sample_frames = 3;
        ok &= Check(incomplete.BeginRun(header), "incomplete fixture header");
        BenchmarkRawSegment seg2 = seg;
        seg2.block = 1;
        ok &= Check(incomplete.BeginSegment(seg2) && incomplete.Append(Sample(0, {1, 10})),
                    "incomplete fixture records partial segment");
        seg2.declared_frames = 1;
        seg2.failed = false;
        ok &= Check(!incomplete.EndSegment(seg2) && !incomplete.IsActive() &&
                    incomplete.Stats().gaps == 2 && incomplete.Stats().rejected == 1,
                    "segment declared complete with missing frames is rejected fail-closed");

        BenchmarkRawSegment failed = seg2;
        failed.block = 2;
        failed.declared_frames = 0;
        failed.failed = true;
        ok &= Check(incomplete.BeginSegment(failed), "failed segment fixture begins");
        failed.declared_frames = 0;
        ok &= Check(incomplete.EndSegment(failed) && incomplete_sink.segments == 2,
                    "explicit failed segment is closed with preserved failure evidence");

        incomplete_sink.fail = true;
        BenchmarkRawSegment blocked = seg2;
        blocked.block = 3;
        blocked.declared_frames = 0;
        ok &= Check(!incomplete.BeginSegment(blocked) && !incomplete.IsActive(),
                    "begin failure leaves logger inactive instead of accepting orphan samples");

        BenchmarkRawSegment mismatched = seg;
        mismatched.run_id = 10;
        incomplete_sink.fail = false;
        ok &= Check(incomplete.BeginSegment(seg) && !incomplete.EndSegment(mismatched) &&
                    incomplete.IsActive(),
                    "mismatched segment identity is rejected without corrupting active state");
    }
    return ok ? 0 : 1;
}
