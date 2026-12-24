#include <hgl/core/ProfileBenchmark.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileBenchmarkDriver: %s", what);
        return ok;
    }

    class FakeDriver : public IBenchmarkDriver
    {
    public:
        uint32_t open_segments = 0;
        uint32_t prepares = 0, runs = 0, drains = 0, teardowns = 0, cancels = 0;
        uint32_t warmups = 0, samples = 0;
        uint32_t fail_on = 0;
        uint32_t fail_drain_on = 0;
        uint32_t fail_teardown_on = 0;
        bool Prepare(const BenchmarkEnvironment &, const BenchmarkScenario &, const BenchmarkVariant &) override
        {
            ++prepares;
            ++open_segments;
            return true;
        }
        BenchmarkSegmentStatus Run(const BenchmarkEnvironment &, const BenchmarkScenario &,
                                   const BenchmarkVariant &, uint32_t warmup, uint32_t sample,
                                   uint32_t &out_frames) override
        {
            ++runs;
            warmups += warmup;
            samples += sample;
            out_frames = sample;
            if (fail_on && runs == fail_on)
                return BenchmarkSegmentStatus::Failed;
            return BenchmarkSegmentStatus::Complete;
        }
        bool Drain(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            ++drains;
            return !fail_drain_on || drains != fail_drain_on;
        }
        bool Teardown(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            ++teardowns;
            if (open_segments)
                --open_segments;
            return !fail_teardown_on || teardowns != fail_teardown_on;
        }
        void Cancel() override { ++cancels; }
    };

    BenchmarkEnvironment MakeEnv()
    {
        BenchmarkEnvironment env;
        env.build = "test";
        env.device = "synthetic";
        env.driver = "1";
        env.width = 1920;
        env.height = 1080;
        env.frame_rate_limit = 60;
        env.random_seed = 17;
        env.profile.level = ProfileLevel::Benchmark;
        env.profile.budget.max_cpu_spans_per_frame = 16;
        env.profile.budget.max_values_per_frame = 64;
        env.profile.budget.max_pending_frames = 2;
        env.profile.budget.max_history_frames = 4;
        return env;
    }

    BenchmarkProtocol MakeProtocol()
    {
        BenchmarkProtocol p;
        p.abba_blocks = 2;
        p.warmup_frames = 30;
        p.sample_frames = 300;
        return p;
    }
}

int main()
{
    const BenchmarkEnvironment env = MakeEnv();
    const BenchmarkScenario scenario{"stable", 300};
    const BenchmarkVariant a{"PerItem", 0}, b{"Composite", 1};
    const BenchmarkProtocol protocol = MakeProtocol();
    static FakeDriver driver;
    BenchmarkSegment segments[8];
    const BenchmarkRunResult result = RunBenchmarkABBA(driver, env, scenario, a, b, protocol, segments, 8);
    bool ok = Check(result.valid && result.completed_segments == 8 && result.failed_segments == 0 &&
                    driver.prepares == 8 && driver.runs == 8 && driver.drains == 8 &&
                    driver.teardowns == 8 && driver.open_segments == 0 &&
                    driver.warmups == 8 * 30 && driver.samples == 8 * 300,
                    "ABBA run prepares and tears down every bounded segment exactly once");
    ok &= Check(segments[0].variant.value == 0 && segments[1].variant.value == 1 &&
                segments[2].variant.value == 1 && segments[3].variant.value == 0 &&
                segments[4].block == 1 && segments[0].segment == 0 && segments[3].segment == 3,
                "A,B,B,A order and block/segment identity are preserved");
    static FakeDriver cancelled;
    BenchmarkProtocol cancel_protocol = protocol;
    cancel_protocol.cancelled_flag = 1;
    const BenchmarkRunResult cancelled_result = RunBenchmarkABBA(cancelled, env, scenario, a, b, cancel_protocol);
    ok &= Check(!cancelled_result.valid && cancelled_result.reason == "cancelled" &&
                cancelled.cancels == 1 && cancelled.prepares == 0 && cancelled.open_segments == 0,
                "bounded cancellation stops before any segment starts");
    static FakeDriver failed;
    failed.fail_on = 2;
    const BenchmarkRunResult failed_result = RunBenchmarkABBA(failed, env, scenario, a, b, protocol);
    ok &= Check(!failed_result.valid && failed_result.failed_segments == 1 &&
                failed.teardowns == 2 && failed.open_segments == 0,
                "failed segment is drained and torn down without leaking platform state");
    static FakeDriver drain_failed;
    drain_failed.fail_drain_on = 2;
    const BenchmarkRunResult drain_failed_result =
        RunBenchmarkABBA(drain_failed, env, scenario, a, b, protocol);
    ok &= Check(!drain_failed_result.valid && drain_failed_result.reason == "segment-failed" &&
                drain_failed_result.failed_segments == 1 &&
                drain_failed_result.completed_segments == 1 &&
                drain_failed.drains == 2 && drain_failed.teardowns == 2,
                "drain failure invalidates the segment and still tears it down");
    static FakeDriver teardown_failed;
    teardown_failed.fail_teardown_on = 8;
    const BenchmarkRunResult teardown_failed_result =
        RunBenchmarkABBA(teardown_failed, env, scenario, a, b, protocol);
    ok &= Check(!teardown_failed_result.valid && teardown_failed_result.reason == "segment-failed" &&
                teardown_failed_result.failed_segments == 1 &&
                teardown_failed_result.completed_segments == 7 &&
                teardown_failed_result.attempted_segments == 8,
                "last-segment teardown failure is not counted as a completed block");
    return ok ? 0 : 1;
}
