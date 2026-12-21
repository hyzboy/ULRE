#pragma once

#include <hgl/core/ProfileBenchmark.h>
#include <hgl/type/ValueArray.h>
#include <hgl/type/ManagedArray.h>
#include <math.h>

namespace hgl::profile
{
    struct BenchmarkRound
    {
        ValueArray<double> frames;
    };

    struct BenchmarkSummary
    {
        bool valid = false;
        uint64_t frame_count = 0;
        uint32_t round_count = 0;
        double mean_frame = 0.0;
        double median = 0.0;
        double p95 = 0.0;
        double p99 = 0.0;
        double minimum = 0.0;
        double maximum = 0.0;
        double mean_of_round_means = 0.0;
        double ci95_low = 0.0;
        double ci95_high = 0.0;
        AnsiString reason;
    };

    inline void SortBenchmarkValues(ValueArray<double> &values)
    {
        const int n = values.GetCount();
        for (int start = n / 2 - 1; start >= 0; --start)
        {
            int root = start;
            while (root * 2 + 1 < n)
            {
                int child = root * 2 + 1;
                if (child + 1 < n && values[child] < values[child + 1])
                    ++child;
                if (!(values[root] < values[child]))
                    break;
                const double tmp = values[root];
                values[root] = values[child];
                values[child] = tmp;
                root = child;
            }
        }
        for (int end = n - 1; end > 0; --end)
        {
            const double tmp = values[0];
            values[0] = values[end];
            values[end] = tmp;
            int root = 0;
            while (root * 2 + 1 < end)
            {
                int child = root * 2 + 1;
                if (child + 1 < end && values[child] < values[child + 1])
                    ++child;
                if (!(values[root] < values[child]))
                    break;
                const double swap = values[root];
                values[root] = values[child];
                values[child] = swap;
                root = child;
            }
        }
    }

    // Linear-interpolation percentile on an ascending sorted array: position p*(n-1).
    inline double BenchmarkPercentile(const ValueArray<double> &sorted, double p)
    {
        const int n = sorted.GetCount();
        if (n <= 0)
            return 0.0;
        const double pos = p * (n - 1);
        const int lo = static_cast<int>(pos);
        const int hi = lo + 1 < n ? lo + 1 : lo;
        const double frac = pos - lo;
        return sorted[lo] + (sorted[hi] - sorted[lo]) * frac;
    }

    inline double BenchmarkTCritical95(const uint32_t df)
    {
        static const double table[] = {
            0.0, 12.706, 4.303, 3.182, 2.776, 2.571, 2.447, 2.365, 2.306, 2.262, 2.228,
            2.201, 2.179, 2.160, 2.145, 2.131, 2.120, 2.110, 2.093, 2.086, 2.080,
            2.074, 2.069, 2.064, 2.060, 2.056, 2.052, 2.048, 2.045, 2.042
        };
        if (df == 0)
            return 0.0;
        if (df <= 30)
            return table[df];
        // Finite-sample upper tail bound: the normal limit is 1.96, while the
        // Student-t critical value is slightly larger for moderate df. This
        // correction stays above t(0.975, df) for all df > 30.
        return 1.96 + (2.5 / static_cast<double>(df));
    }

    // Frames are used for the reported distribution; rounds are the independent unit for the
    // mean confidence interval. A single round has no between-round variance and yields a point CI.
    inline BenchmarkSummary SummarizeBenchmark(const ManagedArray<BenchmarkRound> &rounds)
    {
        BenchmarkSummary out;
        if (rounds.GetCount() == 0)
        {
            out.reason = "no-rounds";
            return out;
        }
        ValueArray<double> all;
        ValueArray<double> round_means;
        double sum = 0.0;
        for (int r = 0; r < rounds.GetCount(); ++r)
        {
            if (rounds[r]->frames.GetCount() == 0)
            {
                out.reason = "empty-round";
                return out;
            }
            double round_sum = 0.0;
            for (int f = 0; f < rounds[r]->frames.GetCount(); ++f)
            {
                const double v = rounds[r]->frames[f];
                if (v != v || v < 0.0 || v > 1.0e300)
                {
                    out.reason = "invalid-sample";
                    return out;
                }
                all.Add(v);
                round_sum += v;
            }
            const double mean = round_sum / rounds[r]->frames.GetCount();
            round_means.Add(mean);
            sum += round_sum;
        }
        out.valid = true;
        out.frame_count = static_cast<uint64_t>(all.GetCount());
        out.round_count = static_cast<uint32_t>(rounds.GetCount());
        out.mean_frame = sum / all.GetCount();
        double mean_sum = 0.0;
        for (int i = 0; i < round_means.GetCount(); ++i)
            mean_sum += round_means[i];
        out.mean_of_round_means = mean_sum / round_means.GetCount();
        out.ci95_low = out.ci95_high = out.mean_of_round_means;
        if (round_means.GetCount() >= 2)
        {
            double variance = 0.0;
            for (int i = 0; i < round_means.GetCount(); ++i)
            {
                const double d = round_means[i] - out.mean_of_round_means;
                variance += d * d;
            }
            variance /= (round_means.GetCount() - 1);
            const double se = sqrt(variance / round_means.GetCount());
            const double margin = BenchmarkTCritical95(round_means.GetCount() - 1) * se;
            out.ci95_low = out.mean_of_round_means - margin;
            out.ci95_high = out.mean_of_round_means + margin;
        }
        ValueArray<double> sorted = all;
        SortBenchmarkValues(sorted);
        out.minimum = sorted[0];
        out.maximum = sorted[sorted.GetCount() - 1];
        out.median = BenchmarkPercentile(sorted, 0.50);
        out.p95 = BenchmarkPercentile(sorted, 0.95);
        out.p99 = BenchmarkPercentile(sorted, 0.99);
        return out;
    }
}
