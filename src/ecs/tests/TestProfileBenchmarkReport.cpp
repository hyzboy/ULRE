#include <hgl/core/ProfileBenchmarkReport.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileBenchmarkReport: %s", what);
        return ok;
    }

    class StringSink : public IBenchmarkReportSink
    {
    public:
        AnsiString value;
        bool fail = false;
        bool Write(const AnsiString &doc) override
        {
            if (fail) return false;
            value = doc;
            return true;
        }
    };

    BenchmarkReport MakeReport()
    {
        BenchmarkReport r;
        r.run_id = 9;
        r.environment.build = "Release";
        r.environment.device = "local-device";
        r.environment.driver = "local-driver";
        r.environment.width = 1920;
        r.environment.height = 1080;
        r.environment.frame_rate_limit = 0;
        r.environment.random_seed = 20261221;
        r.environment.profile.level = ProfileLevel::Benchmark;
        r.environment.profile.budget.max_cpu_spans_per_frame = 256;
        r.environment.profile.budget.max_gpu_spans_per_frame = 64;
        r.environment.profile.budget.max_values_per_frame = 256;
        r.environment.profile.budget.max_pending_frames = 4;
        r.environment.profile.budget.max_history_frames = 8;
        r.scenario.name = "stable";
        r.scenario.frames_per_segment = 300;
        r.protocol.abba_blocks = 15;
        r.raw_stream_path = "out/raw.jsonl";
        r.raw_sample_count = 72000;
        r.raw_stream_complete = true;
        r.baseline.valid = true;
        r.baseline.frame_count = 9000;
        r.baseline.round_count = 30;
        r.baseline.median = 100;
        r.baseline.p95 = 120;
        r.baseline.p99 = 150;
        r.baseline.mean_of_round_means = 101;
        r.baseline.ci95_low = 99;
        r.baseline.ci95_high = 103;
        r.candidate = r.baseline;
        r.candidate.median = 98;
        r.candidate.p95 = 117.6;
        r.candidate.p99 = 150;
        r.candidate.mean_of_round_means = 98;
        r.candidate.ci95_low = 95;
        r.candidate.ci95_high = 98;
        r.comparison = CompareBenchmarks(r.baseline, r.candidate);
        return r;
    }
}

int main()
{
    StringSink sink;
    const BenchmarkReport report = MakeReport();
    AnsiString reason;
    bool ok = Check(VerifyBenchmarkReport(report, reason), "valid report recomputes the same conclusion");
    ok &= Check(WriteBenchmarkReport(report, sink) == BenchmarkReportWriteStatus::Ok &&
                sink.value.Contains("\"schema_version\":1") &&
                sink.value.Contains("\"conclusion\":\"Pass\"") &&
                sink.value.Contains("\"raw_normalized\":false") == false &&
                sink.value.Contains("out/raw.jsonl") && sink.value.Contains("stable"),
                "versioned JSON carries recomputable conclusion and raw stream reference");
    StringSink failed_sink;
    failed_sink.fail = true;
    ok &= Check(WriteBenchmarkReport(report, failed_sink) == BenchmarkReportWriteStatus::WriteFailed &&
                BenchmarkReportExitCode(BenchmarkReportWriteStatus::WriteFailed) == 2,
                "write failure is surfaced with nonzero exit code and no success report");
    BenchmarkReport wrong_schema = report;
    wrong_schema.schema_version = 99;
    ok &= Check(WriteBenchmarkReport(wrong_schema, sink) == BenchmarkReportWriteStatus::InvalidSchema,
                "unknown schema version is rejected");
    BenchmarkReport mismatch = report;
    mismatch.comparison.conclusion = BenchmarkConclusion::Fail;
    ok &= Check(WriteBenchmarkReport(mismatch, sink) == BenchmarkReportWriteStatus::RecomputeMismatch,
                "stored conclusion must match independent recomputation");
    BenchmarkReport incomplete = report;
    incomplete.raw_stream_complete = false;
    ok &= Check(WriteBenchmarkReport(incomplete, sink) == BenchmarkReportWriteStatus::IncompleteRawStream,
                "incomplete raw stream cannot produce a successful report");
    BenchmarkReport under_sampled = report;
    under_sampled.raw_sample_count = 1000;
    ok &= Check(WriteBenchmarkReport(under_sampled, sink) == BenchmarkReportWriteStatus::InvalidSchema &&
                !VerifyBenchmarkReport(under_sampled, reason),
                "report must contain the complete sample count required by its protocol");
    BenchmarkReport missing_env = report;
    missing_env.environment.device.Clear();
    ok &= Check(!VerifyBenchmarkReport(missing_env, reason),
                "report without frozen device identity is rejected");
    return ok ? 0 : 1;
}
