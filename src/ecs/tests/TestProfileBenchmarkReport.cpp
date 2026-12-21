#include <hgl/core/ProfileBenchmarkReport.h>
#include <hgl/core/ProfileBenchmarkText.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/type/Smart.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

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
    constexpr const char *kTelemetryRawPath = "TestProfileBenchmarkReport_telemetry_raw.txt";
    constexpr const char *kLegacyRawPath = "TestProfileBenchmarkReport_legacy_raw.txt";
    constexpr const char *kTamperRawPath = "TestProfileBenchmarkReport_tamper_raw.txt";
    constexpr const char *kZeroRawPath = "TestProfileBenchmarkReport_zero_raw.txt";

    AnsiString ReadText(const char *path)
    {
        hgl::io::OpenFileInputStream input(hgl::ToOSString(path));
        AnsiString out;
        if (!input)
            return out;
        char buffer[4096];
        int64 read = 0;
        while ((read = input->Read(buffer, sizeof(buffer))) > 0)
        {
            AnsiString chunk(buffer, static_cast<int>(read));
            out += chunk;
        }
        return out;
    }

    bool WriteText(const char *path, const AnsiString &text)
    {
        hgl::AutoDelete<hgl::io::FileOutputStream> output(
            hgl::io::CreateFileOutputStream(hgl::ToOSString(path)));
        return output && output->Write(text.c_str(), text.Length()) == text.Length();
    }

    BenchmarkReport MakeReport(const char *raw_path = kRawPath, const bool with_telemetry = false,
                               const uint32_t raw_version = kBenchmarkRawFormatVersion,
                               const bool legal_zero_telemetry = false)
    {
        BenchmarkReport r;
        r.run_id = with_telemetry ? 10 : 9;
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
        r.protocol.require_telemetry = with_telemetry;
        r.raw_stream_path = raw_path;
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

        BenchmarkTelemetrySummary baseline_telemetry;
        BenchmarkTelemetrySummary candidate_telemetry;
        bool written = false;
        {
            BenchmarkRawTextSink raw_sink(raw_path, raw_version);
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
                        if (with_telemetry)
                        {
                            sample.telemetry_state = BenchmarkTelemetryState::Complete;
                            sample.telemetry_flags = legal_zero_telemetry
                                ? 0u : kBenchmarkTelemetryFlagTransactionPresent;
                            sample.cpu_ns = 40000u + frame;
                            sample.gpu_ns = 3000000u + frame;
                            sample.process_private_bytes = 500000000u;
                            sample.process_peak_working_set_bytes = 600000000u;
                            sample.build_ns = legal_zero_telemetry ? 0u : (variant_value == 0u ? 1000u : 900u);
                            sample.register_use_ns = legal_zero_telemetry ? 0u : 30000u;
                            sample.record_ns = legal_zero_telemetry ? 0u : 70000u;
                            sample.retire_ns = legal_zero_telemetry ? 0u : 500u;
                            sample.tx_refs_active = legal_zero_telemetry ? 0u : 2u;
                            sample.use_active_slots = legal_zero_telemetry
                                ? 0u : (variant_value == 0u ? 84u : 20u);
                            sample.index_registers = legal_zero_telemetry ? 0u : 129u;
                            sample.index_queries = legal_zero_telemetry ? 0u : 1u;
                            sample.index_forgets = legal_zero_telemetry ? 0u : 1u;
                            sample.shared_use_requests = legal_zero_telemetry ? 0u : 48u;
                            const uint64_t telemetry[14] = {
                                sample.cpu_ns, sample.gpu_ns, sample.process_private_bytes,
                                sample.process_peak_working_set_bytes,
                                sample.build_ns, sample.register_use_ns, sample.record_ns, sample.retire_ns,
                                sample.tx_refs_active, sample.use_active_slots, sample.index_registers,
                                sample.index_queries, sample.index_forgets, sample.shared_use_requests
                            };
                            hgl::profile::benchmark_raw_detail::AccumulateTelemetry(
                                variant_value == 0u ? baseline_telemetry : candidate_telemetry, telemetry,
                                (sample.telemetry_flags & kBenchmarkTelemetryFlagTransactionPresent) != 0u);
                        }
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
        r.baseline_telemetry = baseline_telemetry;
        r.candidate_telemetry = candidate_telemetry;
        r.raw_stream_complete = written;
        return r;
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestProfileBenchmarkReport"));
    StringSink sink;
    const BenchmarkReport report = MakeReport();
    AnsiString reason;
    bool ok = Check(VerifyBenchmarkReport(report, reason), "valid report recomputes the same conclusion");
    ok &= Check(WriteBenchmarkReport(report, sink) == BenchmarkReportWriteStatus::Ok &&
                sink.value.Contains("\"schema_version\":1") &&
                sink.value.Contains("\"conclusion\":\"Pass\"") &&
                sink.value.Contains("\"raw_normalized\":false") == false &&
                sink.value.Contains("\"scenario_frames_per_segment\":300},\"conclusion\":") &&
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
    const BenchmarkReport telemetry_report = MakeReport(kTelemetryRawPath, true);
    ok &= Check(VerifyBenchmarkReport(telemetry_report, reason),
                "required per-frame telemetry is independently recomputed from raw stream");
    StringSink telemetry_json;
    ok &= Check(WriteBenchmarkReport(telemetry_report, telemetry_json) == BenchmarkReportWriteStatus::Ok &&
                telemetry_json.value.Contains("\"telemetry\":{") &&
                telemetry_json.value.Contains("\"required\":true") &&
                telemetry_json.value.Contains("\"gpu_ns_total\":"),
                "verified telemetry summary is written into the versioned report");
    BenchmarkReport telemetry_tampered = telemetry_report;
    telemetry_tampered.baseline_telemetry.gpu_ns_total += 1u;
    ok &= Check(!VerifyBenchmarkReport(telemetry_tampered, reason) && reason == "recompute-mismatch",
                "telemetry summary tampering is rejected by raw stream recomputation");
    BenchmarkReport telemetry_missing = telemetry_report;
    telemetry_missing.baseline_telemetry = BenchmarkTelemetrySummary{};
    ok &= Check(!VerifyBenchmarkReport(telemetry_missing, reason) && reason == "recompute-mismatch",
                "missing required telemetry summary is rejected");
    const AnsiString telemetry_raw = ReadText(kTelemetryRawPath);
    ok &= Check(telemetry_raw.StartsWith("ULREBENCH 2 ") && telemetry_raw.Contains("M build ") &&
                telemetry_raw.Contains("\nB 0 0 0 300 ") && telemetry_raw.Contains("\nE 14 3 0 300 0\n") &&
                telemetry_raw.Contains(" 1 0 1 1 14 "),
                "raw v2 records environment, protocol, begin/end, telemetry state and sample status explicitly");

    AnsiString reordered = telemetry_raw;
    ok &= Check(reordered.Replace("B 0 1 1 300 ", "B 0 2 1 300 ") == 1 &&
                WriteText(kTamperRawPath, reordered),
                "tamper fixture reorders segment begin evidence");
    BenchmarkReport reordered_report = telemetry_report;
    reordered_report.raw_stream_path = kTamperRawPath;
    ok &= Check(!VerifyBenchmarkReport(reordered_report, reason) && reason == "raw-stream-invalid",
                "non-ABBA segment order is rejected even when per-segment frames are intact");

    AnsiString missing_end = telemetry_raw;
    ok &= Check(missing_end.Replace("E 14 3 0 300 0\n", "") == 1 &&
                WriteText(kTamperRawPath, missing_end),
                "tamper fixture removes final segment end");
    BenchmarkReport missing_end_report = telemetry_report;
    missing_end_report.raw_stream_path = kTamperRawPath;
    ok &= Check(!VerifyBenchmarkReport(missing_end_report, reason) && reason == "raw-stream-invalid",
                "missing final segment end is rejected");

    AnsiString failed_end = telemetry_raw;
    ok &= Check(failed_end.Replace("E 14 3 0 300 0\n", "E 14 3 0 300 1\n") == 1 &&
                WriteText(kTamperRawPath, failed_end),
                "tamper fixture marks final segment failed");
    BenchmarkReport failed_end_report = telemetry_report;
    failed_end_report.raw_stream_path = kTamperRawPath;
    ok &= Check(!VerifyBenchmarkReport(failed_end_report, reason) && reason == "raw-stream-invalid",
                "failed segment evidence cannot produce a successful formal report");

    AnsiString residual = telemetry_raw;
    residual += "S 0 0 0 0 1 1";
    ok &= Check(WriteText(kTamperRawPath, residual),
                "tamper fixture appends unterminated trailing record");
    BenchmarkReport residual_report = telemetry_report;
    residual_report.raw_stream_path = kTamperRawPath;
    ok &= Check(!VerifyBenchmarkReport(residual_report, reason) && reason == "raw-stream-invalid",
                "unterminated trailing record is rejected instead of ignored");

    AnsiString wrong_device = telemetry_raw;
    ok &= Check(wrong_device.Replace("M device 6c6f63616c2d646576696365", "M device 6c6f63616c2d646576696366") == 1 &&
                WriteText(kTamperRawPath, wrong_device),
                "tamper fixture changes raw device metadata");
    BenchmarkReport wrong_device_report = telemetry_report;
    wrong_device_report.raw_stream_path = kTamperRawPath;
    ok &= Check(!VerifyBenchmarkReport(wrong_device_report, reason) && reason == "raw-stream-invalid",
                "raw environment metadata must match the report environment");

    AnsiString missing_telemetry = telemetry_raw;
    ok &= Check(missing_telemetry.Replace(
                    "\nS 0 0 0 0 10000 1 0 1 1 14 40000 3000000 500000000 600000000 1000 30000 70000 500 2 84 129 1 1 48",
                    "\nS 0 0 0 0 10000 1 0 2 0 0") == 1 &&
                WriteText(kTamperRawPath, missing_telemetry),
                "tamper fixture marks first telemetry sample as collection error");
    BenchmarkReport missing_telemetry_report = telemetry_report;
    missing_telemetry_report.raw_stream_path = kTamperRawPath;
    ok &= Check(!VerifyBenchmarkReport(missing_telemetry_report, reason) &&
                reason == "raw-stream-invalid",
                "telemetry collection error cannot satisfy required telemetry");

    const BenchmarkReport zero_report = MakeReport(kZeroRawPath, true,
                                                   kBenchmarkRawFormatVersion, true);
    ok &= Check(VerifyBenchmarkReport(zero_report, reason) &&
                zero_report.baseline_telemetry.tx_present_frames == 0u &&
                zero_report.candidate_telemetry.tx_present_frames == 0u &&
                zero_report.baseline_telemetry.use_active_slots_max == 0u &&
                zero_report.baseline_telemetry.register_use_ns_total == 0u,
                "present telemetry with legal zero values or absent frame transaction remains valid");
    StringSink zero_json;
    ok &= Check(WriteBenchmarkReport(zero_report, zero_json) == BenchmarkReportWriteStatus::Ok &&
                zero_json.value.Contains("\"process_private_bytes_max\":500000000") &&
                zero_json.value.Contains("\"tx_present_frames\":0"),
                "report JSON uses process memory names and exposes transaction presence count");

    BenchmarkReport legacy_report = MakeReport(kLegacyRawPath, false, 1u);
    ok &= Check(VerifyBenchmarkReport(legacy_report, reason),
                "legacy v1 raw stream remains readable for non-telemetry compatibility");
    legacy_report.protocol.require_telemetry = true;
    ok &= Check(!VerifyBenchmarkReport(legacy_report, reason) && reason == "raw-stream-invalid",
                "legacy v1 cannot satisfy formal require_telemetry evidence");

    BenchmarkReportFileSink file_sink("TestProfileBenchmarkReport_out.json");
    ok &= Check(file_sink.IsOpen() &&
                WriteBenchmarkReport(report, file_sink) == BenchmarkReportWriteStatus::Ok,
                "file report sink writes a verified report");
    hgl::filesystem::DeletePath(hgl::ToOSString("TestProfileBenchmarkReport_out.json"));
    hgl::filesystem::DeletePath(hgl::ToOSString(kRawPath));
    hgl::filesystem::DeletePath(hgl::ToOSString(kTelemetryRawPath));
    hgl::filesystem::DeletePath(hgl::ToOSString(kLegacyRawPath));
    hgl::filesystem::DeletePath(hgl::ToOSString(kTamperRawPath));
    hgl::filesystem::DeletePath(hgl::ToOSString(kZeroRawPath));
    return ok ? 0 : 1;
}
