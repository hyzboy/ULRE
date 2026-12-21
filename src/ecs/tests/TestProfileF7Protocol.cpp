#include <hgl/core/ProfileBenchmark.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileF7Protocol: %s", what);
        return ok;
    }

    struct CountingDriver : IBenchmarkDriver
    {
        uint32_t prepares = 0, runs = 0, drains = 0, teardowns = 0;
        uint32_t warmups = 0, samples = 0;
        uint32_t fail_at = 0;
        uint32_t second_fail_at = 0;
        uint32_t fail_drain_at = 0;
        uint32_t fail_teardown_at = 0;

        bool Prepare(const BenchmarkEnvironment &, const BenchmarkScenario &,
                     const BenchmarkVariant &) override
        {
            ++prepares;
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
            if ((fail_at && runs == fail_at) || (second_fail_at && runs == second_fail_at))
                return BenchmarkSegmentStatus::Failed;
            return BenchmarkSegmentStatus::Complete;
        }
        bool Drain(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            ++drains;
            return !fail_drain_at || drains != fail_drain_at;
        }
        bool Teardown(const BenchmarkEnvironment &, const BenchmarkVariant &) override
        {
            ++teardowns;
            return !fail_teardown_at || teardowns != fail_teardown_at;
        }
        void Cancel() override {}
    };

    BenchmarkEnvironment Env()
    {
        BenchmarkEnvironment env;
        env.build = "Release";
        env.device = "local-vulkan-device";
        env.driver = "local-driver";
        env.width = 1920;
        env.height = 1080;
        env.frame_rate_limit = 0;
        env.random_seed = 20261221;
        env.profile.level = ProfileLevel::Benchmark;
        env.profile.budget.max_cpu_spans_per_frame = 256;
        env.profile.budget.max_gpu_spans_per_frame = 64;
        env.profile.budget.max_values_per_frame = 256;
        env.profile.budget.max_pending_frames = 4;
        env.profile.budget.max_history_frames = 8;
        return env;
    }

    BenchmarkProtocol Protocol()
    {
        BenchmarkProtocol p;
        p.abba_blocks = 15;
        p.warmup_frames = 30;
        p.sample_frames = 300;
        p.max_failed_blocks = 0;
        return p;
    }
}

int main()
{
    const BenchmarkEnvironment env = Env();
    const BenchmarkProtocol protocol = Protocol();
    const BenchmarkScenario scenario{"stable", 300};
    const BenchmarkVariant a{"PerItem", 0}, b{"Composite", 1};

    CountingDriver driver;
    BenchmarkSegment segments[60];
    const BenchmarkRunResult result =
        RunBenchmarkABBA(driver, env, scenario, a, b, protocol, segments, 60);
    bool ok = Check(result.valid && result.completed_segments == 60 &&
                    result.failed_segments == 0 &&
                    driver.prepares == 60 && driver.runs == 60 &&
                    driver.drains == 60 && driver.teardowns == 60 &&
                    driver.warmups == 60u * 30u && driver.samples == 60u * 300u,
                    "F7 protocol runs 15 complete ABBA blocks with warmup 30 and sample 300");
    for (uint32_t i = 0; i < 60u && ok; ++i)
        ok &= segments[i].block == i / 4u && segments[i].segment == i % 4u &&
              segments[i].variant.value == ((i % 4u == 0u || i % 4u == 3u) ? 0u : 1u);

    BenchmarkEnvironment invalid = env;
    invalid.build.Clear();
    CountingDriver no_run;
    const BenchmarkRunResult rejected = RunBenchmarkABBA(no_run, invalid, scenario, a, b, protocol);
    ok &= Check(!rejected.valid && rejected.reason == "invalid-protocol" && no_run.prepares == 0,
                "missing frozen environment field rejects before sampling");

    CountingDriver failed;
    failed.fail_at = 3;
    BenchmarkProtocol retry_policy = protocol;
    retry_policy.max_failed_blocks = 1;
    BenchmarkSegment retry_segments[64];
    const BenchmarkRunResult failed_result =
        RunBenchmarkABBA(failed, env, scenario, a, b, retry_policy, retry_segments, 64);
    ok &= Check(failed_result.valid && failed_result.valid_blocks == 15 &&
                failed_result.failed_blocks == 1 && failed_result.completed_segments == 63 &&
                failed_result.failed_segments == 1 && failed_result.attempted_segments == 64 &&
                failed.drains == 64 && failed.teardowns == 64,
                "a failed block is preserved and replenished by a full ABBA block");
    ok &= Check(retry_segments[2].status == BenchmarkSegmentStatus::Failed &&
                retry_segments[2].block == 0 &&
                retry_segments[3].status == BenchmarkSegmentStatus::Complete &&
                retry_segments[4].block == 1 && retry_segments[63].block == 15,
                "failed segment evidence is not overwritten by the retry block");
    CountingDriver no_retry;
    no_retry.fail_at = 3;
    BenchmarkProtocol strict_protocol = protocol;
    strict_protocol.max_failed_blocks = 0;
    const BenchmarkRunResult strict_result =
        RunBenchmarkABBA(no_retry, env, scenario, a, b, strict_protocol);
    ok &= Check(!strict_result.valid && strict_result.reason == "segment-failed" &&
                no_retry.teardowns == 3,
                "zero failure allowance rejects a failed segment without sampling a retry");
    CountingDriver two_failures;
    two_failures.fail_at = 3;
    two_failures.second_fail_at = 7;
    BenchmarkProtocol one_retry = protocol;
    one_retry.max_failed_blocks = 1;
    const BenchmarkRunResult over_limit =
        RunBenchmarkABBA(two_failures, env, scenario, a, b, one_retry);
    ok &= Check(!over_limit.valid && over_limit.reason == "failed-blocks-exceeded" &&
                over_limit.failed_blocks == 2 && over_limit.attempted_segments == 8,
                "replenishment is bounded by the frozen failed-block limit");

    CountingDriver last_teardown;
    last_teardown.fail_teardown_at = 60;
    BenchmarkSegment last_segments[60];
    const BenchmarkRunResult last_result =
        RunBenchmarkABBA(last_teardown, env, scenario, a, b, protocol, last_segments, 60);
    ok &= Check(!last_result.valid && last_result.reason == "segment-failed" &&
                last_result.valid_blocks == 14 && last_result.failed_segments == 1 &&
                last_result.completed_segments == 59 && last_result.attempted_segments == 60 &&
                last_segments[59].status == BenchmarkSegmentStatus::Failed &&
                last_segments[59].sample_status.state == SampleState::Error,
                "last-segment teardown failure fails the run and is preserved as failed evidence");

    CountingDriver drain_retry;
    drain_retry.fail_drain_at = 3;
    BenchmarkProtocol retry_once = protocol;
    retry_once.max_failed_blocks = 1;
    BenchmarkSegment drain_segments[64];
    const BenchmarkRunResult drain_result =
        RunBenchmarkABBA(drain_retry, env, scenario, a, b, retry_once, drain_segments, 64);
    ok &= Check(drain_result.valid && drain_result.valid_blocks == 15 &&
                drain_result.failed_blocks == 1 && drain_result.failed_segments == 1 &&
                drain_result.attempted_segments == 64 &&
                drain_segments[2].status == BenchmarkSegmentStatus::Failed &&
                drain_segments[4].block == 1 && drain_retry.teardowns == 64,
                "drain failure invalidates and replenishes the complete ABBA block");
    return ok ? 0 : 1;
}
