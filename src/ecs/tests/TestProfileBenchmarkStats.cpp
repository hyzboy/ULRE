#include <hgl/core/ProfileBenchmarkStats.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileBenchmarkStats: %s", what);
        return ok;
    }

    bool Near(double a, double b, double eps = 1e-6)
    {
        return (a > b ? a - b : b - a) <= eps;
    }
}

int main()
{
    ManagedArray<BenchmarkRound> rounds;
    BenchmarkRound *round = rounds.Create();
    for (int i = 1; i <= 100; ++i)
        round->frames.Add(static_cast<double>(i));
    const BenchmarkSummary one = SummarizeBenchmark(rounds);
    bool ok = Check(one.valid && one.frame_count == 100 && one.round_count == 1 &&
                    Near(one.mean_frame, 50.5) && Near(one.median, 50.5) &&
                    Near(one.p95, 95.05) && Near(one.p99, 99.01) &&
                    Near(one.minimum, 1.0) && Near(one.maximum, 100.0) &&
                    Near(one.ci95_low, 50.5) && Near(one.ci95_high, 50.5),
                    "known 1..100 samples match frozen linear percentile and single-round CI");
    ManagedArray<BenchmarkRound> two;
    BenchmarkRound *r1 = two.Create();
    BenchmarkRound *r2 = two.Create();
    r1->frames.Add(10); r1->frames.Add(20);
    r2->frames.Add(30); r2->frames.Add(40);
    const BenchmarkSummary second = SummarizeBenchmark(two);
    const double expected_margin = 12.7062047 * 10.0;
    ok &= Check(second.valid && Near(second.mean_of_round_means, 25.0) &&
                Near(second.mean_frame, 25.0) &&
                second.ci95_low < second.mean_of_round_means &&
                second.ci95_high > second.mean_of_round_means &&
                Near(second.ci95_low, 25.0 - expected_margin, 0.01) &&
                Near(second.ci95_high, 25.0 + expected_margin, 0.01),
                "confidence interval uses round means and Student t for two rounds");
    ManagedArray<BenchmarkRound> empty;
    BenchmarkRound *bad = empty.Create();
    bad->frames.Add(-1.0);
    const BenchmarkSummary invalid = SummarizeBenchmark(empty);
    ok &= Check(!invalid.valid && invalid.reason == "invalid-sample" &&
                !SummarizeBenchmark(ManagedArray<BenchmarkRound>{}).valid,
                "negative samples and empty round sets fail explicitly");
    ok &= Check(BenchmarkTCritical95(31) > 2.0 && BenchmarkTCritical95(31) < 2.1 &&
                BenchmarkTCritical95(100) > 1.96 && BenchmarkTCritical95(100) < 2.01,
                "Student-t critical values stay above the normal limit for df > 30");
    return ok ? 0 : 1;
}
