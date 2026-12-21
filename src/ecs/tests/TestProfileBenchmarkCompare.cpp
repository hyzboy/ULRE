#include <hgl/core/ProfileBenchmarkCompare.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileBenchmarkCompare: %s", what);
        return ok;
    }

    bool Near(double a, double b)
    {
        return (a > b ? a - b : b - a) < 1e-6;
    }

    BenchmarkSummary Make(double median, double p95, double p99, double mean, double lo, double hi)
    {
        BenchmarkSummary s;
        s.valid = true;
        s.frame_count = 9000;
        s.round_count = 30;
        s.median = median;
        s.p95 = p95;
        s.p99 = p99;
        s.mean_frame = mean;
        s.mean_of_round_means = mean;
        s.ci95_low = lo;
        s.ci95_high = hi;
        return s;
    }
}

int main()
{
    const BenchmarkSummary base = Make(100, 120, 150, 101, 99, 103);
    const BenchmarkSummary better = Make(98, 117.6, 151.5, 98, 95, 98);
    const BenchmarkComparison pass = CompareBenchmarks(base, better);
    bool ok = Check(pass.conclusion == BenchmarkConclusion::Pass &&
                    Near(pass.median_improvement_percent, 2.0) &&
                    Near(pass.p95_improvement_percent, 2.0) &&
                    Near(pass.p99_regression_percent, 1.0) &&
                    pass.ci_non_overlap && pass.direction_correct,
                    "exact 2% improvement, 1% P99 regression and non-overlapping CI pass");
    const BenchmarkSummary overlap = Make(98, 117.6, 150, 99, 96, 100);
    ok &= Check(CompareBenchmarks(base, overlap).conclusion == BenchmarkConclusion::Fail &&
                CompareBenchmarks(base, overlap).reason == "ci-overlap",
                "overlapping confidence intervals fail even when medians improve");
    const BenchmarkSummary p99_bad = Make(98, 117.6, 151.6, 98, 95, 98);
    ok &= Check(CompareBenchmarks(base, p99_bad).conclusion == BenchmarkConclusion::Fail &&
                CompareBenchmarks(base, p99_bad).reason == "p99-regressed",
                "P99 regression above 1% fails");
    const BenchmarkSummary worse = Make(102, 124, 155, 103, 102, 104);
    ok &= Check(CompareBenchmarks(base, worse).conclusion == BenchmarkConclusion::Fail,
                "worse candidate cannot pass");
    BenchmarkSummary zero = base;
    zero.median = 0;
    ok &= Check(CompareBenchmarks(zero, better).conclusion == BenchmarkConclusion::Insufficient &&
                CompareBenchmarks(zero, better).reason == "invalid-baseline-or-threshold",
                "zero baseline is insufficient instead of dividing by zero");
    BenchmarkSummary short_candidate = better;
    short_candidate.frame_count = 8999;
    ok &= Check(CompareBenchmarks(base, short_candidate).conclusion == BenchmarkConclusion::Insufficient &&
                CompareBenchmarks(base, short_candidate).reason == "sample-count-mismatch",
                "different sample counts are not compared");
    return ok ? 0 : 1;
}
