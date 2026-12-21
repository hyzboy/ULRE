#pragma once

#include <hgl/core/ProfileBenchmarkStats.h>

namespace hgl::profile
{
    struct BenchmarkThresholds
    {
        double min_improvement_percent = 2.0;
        double max_p99_regression_percent = 1.0;
    };

    enum class BenchmarkConclusion : uint8_t { Pass, Fail, Insufficient };

    struct BenchmarkComparison
    {
        BenchmarkConclusion conclusion = BenchmarkConclusion::Insufficient;
        double median_improvement_percent = 0.0;
        double p95_improvement_percent = 0.0;
        double p99_regression_percent = 0.0;
        bool ci_non_overlap = false;
        bool direction_correct = false;
        bool sample_valid = false;
        AnsiString reason;
    };

    // A is the baseline, B is the candidate; lower frame time is better.
    inline BenchmarkComparison CompareBenchmarks(const BenchmarkSummary &baseline,
                                                  const BenchmarkSummary &candidate,
                                                  const BenchmarkThresholds &thresholds = {})
    {
        BenchmarkComparison out;
        if (!baseline.valid || !candidate.valid)
        {
            out.reason = "invalid-summary";
            return out;
        }
        if (baseline.frame_count != candidate.frame_count ||
            baseline.round_count != candidate.round_count ||
            baseline.frame_count == 0 || baseline.round_count == 0)
        {
            out.reason = "sample-count-mismatch";
            return out;
        }
        if (!(baseline.median > 0.0) || !(baseline.p95 > 0.0) || !(baseline.p99 > 0.0) ||
            thresholds.min_improvement_percent < 0.0 || thresholds.max_p99_regression_percent < 0.0)
        {
            out.reason = "invalid-baseline-or-threshold";
            return out;
        }
        out.sample_valid = true;
        out.median_improvement_percent = (baseline.median - candidate.median) / baseline.median * 100.0;
        out.p95_improvement_percent = (baseline.p95 - candidate.p95) / baseline.p95 * 100.0;
        out.p99_regression_percent = (candidate.p99 - baseline.p99) / baseline.p99 * 100.0;
        out.ci_non_overlap = candidate.ci95_high < baseline.ci95_low;
        out.direction_correct = candidate.mean_of_round_means < baseline.mean_of_round_means;

        constexpr double kEpsilon = 1.0e-9;
        const bool imp = out.median_improvement_percent + kEpsilon >= thresholds.min_improvement_percent &&
                         out.p95_improvement_percent + kEpsilon >= thresholds.min_improvement_percent;
        // Equality is allowed for regression: "no more than" the configured limit.
        const bool no_p99_regression = out.p99_regression_percent <= thresholds.max_p99_regression_percent + kEpsilon;
        if (imp && no_p99_regression && out.ci_non_overlap && out.direction_correct)
        {
            out.conclusion = BenchmarkConclusion::Pass;
            out.reason = "thresholds-met";
        }
        else
        {
            out.conclusion = BenchmarkConclusion::Fail;
            out.reason = !imp ? "median-or-p95-insufficient" :
                         !no_p99_regression ? "p99-regressed" :
                         !out.direction_correct ? "ci-direction-invalid" :
                         !out.ci_non_overlap ? "ci-overlap" : "failed";
        }
        return out;
    }
}
