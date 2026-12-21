#include <hgl/core/ProfileBenchmarkReport.h>
#include <hgl/core/ProfileBenchmarkText.h>
#include <hgl/filesystem/FileSystem.h>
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

    constexpr uint32_t kBlocks = 15u;
    constexpr uint32_t kFrames = 300u;
    constexpr const char *kRawPath = "TestProfileBenchmarkReport_raw.txt";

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
        r.scenario.frames_per_segment = static_cast<uint32_t>(kFrames);
        r.protocol.abba_blocks = static_cast<uint32_t>(kBlocks);
        r.raw_stream_path = kRawPath;
        r.raw_sample_count = static_cast<uint64_t>(kBlocks) * 4u * kFrames;
        r.raw_stream_complete = true;

        ManagedArray<BenchmarkRound> baseline_rounds;
        ManagedArray<BenchmarkRound> candidate_rounds;
        for (uint32_t i = 0; i < kBlocks * 2u; ++i)
        {
            baseline_rounds.Create();
            candidate_rounds.Create();
        }
        BenchmarkRawHeader raw_header;
        raw_header.run_id = r.run_id;
        raw_header.environment = r.environment;
        raw_header.scenario = r.scenario;
        raw_header.protocol = r.protocol;

        bool written = false;
        {
            BenchmarkRawTextSink raw_sink(kRawPath);
            written = raw_sink.IsOpen() && raw_sink.WriteHeader(raw_header) && raw_sink.FlushHeader();
            uint64_t next_frame_key = 1;
            for (uint32_t block = 0; block < kBlocks && written; ++block)
            {
                for (uint32_t ordinal = 0; ordinal < 4u && written; ++ordinal)
                {
                    const uint32_t variant_value = (ordinal == 0u || ordinal == 3u) ? 0u : 1u;
                    const uint32_t round_index = block * 2u + (ordinal >= 2u ? 1u : 0u);
                    BenchmarkRound *round = variant_value == 0u
                        ? baseline_rounds[static_cast<int>(round_index)]
                        : candidate_rounds[static_cast<int>(round_index)];
                    BenchmarkRawSegment segment;
                    segment.run_id = r.run_id;
                    segment.block = block;
                    segment.segment = ordinal;
                    segment.variant.name = variant_value == 0u ? "PerItem" : "Composite";
                    segment.variant.value = variant_value;
                    segment.expected_frames = kFrames;
                    segment.declared_frames = kFrames;
                    written = raw_sink.BeginSegment(segment);
                    for (uint32_t frame = 0; frame < kFrames && written; ++frame)
                    {
                        const uint64_t baseline_ns = 10000u + static_cast<uint64_t>(round_index) * 10u +
                                                     static_cast<uint64_t>(frame % 7u);
                        const uint64_t candidate_ns = 9700u + static_cast<uint64_t>(round_index) +
                                                      static_cast<uint64_t>(frame % 5u);
                        const uint64_t duration = variant_value == 0u ? baseline_ns : candidate_ns;
                        round->frames.Add(static_cast<double>(duration));
                        BenchmarkSample sample;
                        sample.segment_frame = frame;
                        sample.frame_key = {1u, next_frame_key++};
                        sample.wall_ns = duration;
                        sample.status = {SampleState::Complete, SampleReason::None};
                        sample.source_revision = frame + 1u;
                        written = raw_sink.WriteSample(segment, sample);
                    }
                    written = written && raw_sink.EndSegment(segment);
                }
            }
            written = written && raw_sink.Flush();
        }

        r.baseline = SummarizeBenchmark(baseline_rounds);
        r.candidate = SummarizeBenchmark(candidate_rounds);
        r.comparison = CompareBenchmarks(r.baseline, r.candidate);
        r.raw_stream_complete = written;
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
                sink.value.Contains(kRawPath) && sink.value.Contains("stable"),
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
    BenchmarkReport tampered = report;
    tampered.baseline.median += 1.0;
    ok &= Check(!VerifyBenchmarkReport(tampered, reason) && reason == "recompute-mismatch",
                "summary tampering is rejected by independent raw stream recomputation");
    BenchmarkReport missing_raw = report;
    missing_raw.raw_stream_path = "TestProfileBenchmarkReport_missing.txt";
    ok &= Check(!VerifyBenchmarkReport(missing_raw, reason) && reason == "raw-stream-unreadable",
                "missing raw stream cannot validate a report");
    BenchmarkReportFileSink file_sink("TestProfileBenchmarkReport_out.json");
    ok &= Check(file_sink.IsOpen() &&
                WriteBenchmarkReport(report, file_sink) == BenchmarkReportWriteStatus::Ok,
                "file report sink writes a verified report");
    hgl::filesystem::DeletePath(hgl::ToOSString("TestProfileBenchmarkReport_out.json"));
    hgl::filesystem::DeletePath(hgl::ToOSString(kRawPath));
    return ok ? 0 : 1;
}
