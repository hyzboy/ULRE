#pragma once

#include <hgl/core/ProfileBenchmarkCompare.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/utf.h>
#include <stdio.h>

namespace hgl::profile
{
    constexpr uint32_t kBenchmarkReportSchemaVersion = 1;

    /// Per-variant telemetry totals/maxes recomputed from the raw trailing tokens.
    /// Percentile analysis remains available from the retained per-frame raw samples.
    struct BenchmarkTelemetrySummary
    {
        bool valid = false;
        uint64_t frames = 0u;
        uint64_t cpu_ns_total = 0u;
        uint64_t gpu_ns_total = 0u;
        uint64_t build_ns_total = 0u;
        uint64_t register_use_ns_total = 0u;
        uint64_t record_ns_total = 0u;
        uint64_t retire_ns_total = 0u;
        uint64_t memory_bytes_max = 0u;
        uint64_t peak_memory_bytes_max = 0u;
        uint64_t use_active_slots_max = 0u;
        uint64_t tx_refs_active_max = 0u;
        uint64_t index_registers_total = 0u;
        uint64_t index_queries_total = 0u;
        uint64_t index_forgets_total = 0u;
        uint64_t shared_use_requests_total = 0u;
    };

    struct BenchmarkReport
    {
        uint32_t schema_version = kBenchmarkReportSchemaVersion;
        uint64_t run_id = 0;
        BenchmarkEnvironment environment;
        BenchmarkScenario scenario;
        BenchmarkProtocol protocol;
        BenchmarkSummary baseline;
        BenchmarkSummary candidate;
        BenchmarkComparison comparison;
        BenchmarkTelemetrySummary baseline_telemetry;
        BenchmarkTelemetrySummary candidate_telemetry;
        AnsiString raw_stream_path;
        uint64_t raw_sample_count = 0;
        bool raw_stream_complete = false;
    };

    enum class BenchmarkReportWriteStatus : uint8_t
    {
        Ok, InvalidSchema, EmptyReport, IncompleteRawStream, RecomputeMismatch, WriteFailed
    };

    class IBenchmarkReportSink
    {
    public:
        virtual ~IBenchmarkReportSink() = default;
        virtual bool Write(const AnsiString &document) = 0;
    };

    inline AnsiString BenchmarkNumber(double value)
    {
        char buffer[64] = {};
        snprintf(buffer, sizeof(buffer), "%.9g", value);
        return AnsiString(buffer);
    }

    inline void AppendJsonEscaped(AnsiString &out, const AnsiString &value)
    {
        for (int i = 0; i < value.Length(); ++i)
        {
            const char ch = value[i];
            switch (ch)
            {
                case '"': out += AnsiString("\\\""); break;
                case '\\': out += AnsiString("\\\\"); break;
                case '\n': out += AnsiString("\\n"); break;
                case '\r': out += AnsiString("\\r"); break;
                case '\t': out += AnsiString("\\t"); break;
                default:
                    if (ch >= 0x20)
                    {
                        const char single[2] = {ch, 0};
                        out += AnsiString(single);
                    }
                    break;
            }
        }
    }

    // Canonical raw stream text format (also written by BenchmarkRawTextSink):
    //   ULREBENCH 1 <run_id> <frames_per_segment> <abba_blocks> <scenario>
    //   S <variant_value> <block> <ordinal> <frame_index> <duration_ns> <sample_state>
    // ordinal 0/3 is baseline A, ordinal 1/2 is candidate B. The verifier reads the
    // stream independently and never trusts the report's stored summary fields.
    namespace benchmark_raw_detail
    {
        inline bool NextRawToken(const char *&cursor, const char *&token, int &length)
        {
            while (*cursor == ' ' || *cursor == '\t' || *cursor == '\r' || *cursor == '\n')
                ++cursor;
            if (!*cursor)
                return false;
            token = cursor;
            while (*cursor && *cursor != ' ' && *cursor != '\t' && *cursor != '\r' && *cursor != '\n')
                ++cursor;
            length = static_cast<int>(cursor - token);
            return true;
        }

        inline bool ParseRawU64(const char *token, const int length, uint64 &out)
        {
            if (length <= 0)
                return false;
            uint64 value = 0;
            for (int i = 0; i < length; ++i)
            {
                const char ch = token[i];
                if (ch < '0' || ch > '9')
                    return false;
                const uint64 digit = static_cast<uint64>(ch - '0');
                if (value > (UINT64_MAX - digit) / 10u)
                    return false;
                value = value * 10u + digit;
            }
            out = value;
            return true;
        }

        inline bool RawTokenEq(const char *token, const int length, const char *expected)
        {
            int i = 0;
            for (; i < length && expected[i]; ++i)
                if (token[i] != expected[i])
                    return false;
            return i == length && expected[i] == 0;
        }

        inline bool RawNearlyEqual(const double a, const double b)
        {
            const double scale = (a < 0.0 ? -a : a) + (b < 0.0 ? -b : b) + 1.0;
            const double diff = a - b;
            return (diff < 0.0 ? -diff : diff) <= 1.0e-9 * scale;
        }

        inline bool RawSummaryEqual(const BenchmarkSummary &a, const BenchmarkSummary &b)
        {
            return a.valid == b.valid && a.frame_count == b.frame_count &&
                   a.round_count == b.round_count &&
                   RawNearlyEqual(a.mean_frame, b.mean_frame) &&
                   RawNearlyEqual(a.median, b.median) &&
                   RawNearlyEqual(a.p95, b.p95) &&
                   RawNearlyEqual(a.p99, b.p99) &&
                   RawNearlyEqual(a.minimum, b.minimum) &&
                   RawNearlyEqual(a.maximum, b.maximum) &&
                   RawNearlyEqual(a.mean_of_round_means, b.mean_of_round_means) &&
                   RawNearlyEqual(a.ci95_low, b.ci95_low) &&
                   RawNearlyEqual(a.ci95_high, b.ci95_high);
        }

        inline bool RawTelemetryEqual(const BenchmarkTelemetrySummary &a,
                                      const BenchmarkTelemetrySummary &b)
        {
            return a.valid == b.valid && a.frames == b.frames &&
                   a.cpu_ns_total == b.cpu_ns_total && a.gpu_ns_total == b.gpu_ns_total &&
                   a.build_ns_total == b.build_ns_total &&
                   a.register_use_ns_total == b.register_use_ns_total &&
                   a.record_ns_total == b.record_ns_total &&
                   a.retire_ns_total == b.retire_ns_total &&
                   a.memory_bytes_max == b.memory_bytes_max &&
                   a.peak_memory_bytes_max == b.peak_memory_bytes_max &&
                   a.use_active_slots_max == b.use_active_slots_max &&
                   a.tx_refs_active_max == b.tx_refs_active_max &&
                   a.index_registers_total == b.index_registers_total &&
                   a.index_queries_total == b.index_queries_total &&
                   a.index_forgets_total == b.index_forgets_total &&
                   a.shared_use_requests_total == b.shared_use_requests_total;
        }

        inline void AccumulateTelemetry(BenchmarkTelemetrySummary &out,
                                        const uint64_t telemetry[14])
        {
            out.valid = true;
            ++out.frames;
            out.cpu_ns_total += telemetry[0];
            out.gpu_ns_total += telemetry[1];
            if (telemetry[2] > out.memory_bytes_max) out.memory_bytes_max = telemetry[2];
            if (telemetry[3] > out.peak_memory_bytes_max) out.peak_memory_bytes_max = telemetry[3];
            out.build_ns_total += telemetry[4];
            out.register_use_ns_total += telemetry[5];
            out.record_ns_total += telemetry[6];
            out.retire_ns_total += telemetry[7];
            if (telemetry[8] > out.tx_refs_active_max) out.tx_refs_active_max = telemetry[8];
            if (telemetry[9] > out.use_active_slots_max) out.use_active_slots_max = telemetry[9];
            out.index_registers_total += telemetry[10];
            out.index_queries_total += telemetry[11];
            out.index_forgets_total += telemetry[12];
            out.shared_use_requests_total += telemetry[13];
        }
    } // namespace benchmark_raw_detail

    inline bool VerifyBenchmarkReport(const BenchmarkReport &report, AnsiString &reason)
    {
        if (report.schema_version != kBenchmarkReportSchemaVersion)
        {
            reason = "schema-incompatible";
            return false;
        }
        if (report.run_id == 0 || report.raw_stream_path.IsEmpty() || report.raw_sample_count == 0)
        {
            reason = "empty-or-missing-report-data";
            return false;
        }
        if (!report.raw_stream_complete)
        {
            reason = "incomplete-raw-stream";
            return false;
        }
        if (!report.environment.profile.IsValid() || report.environment.build.IsEmpty() ||
            report.environment.device.IsEmpty() || report.environment.driver.IsEmpty() ||
            report.environment.width == 0 || report.environment.height == 0 ||
            report.protocol.abba_blocks == 0 || report.protocol.sample_frames == 0 ||
            report.scenario.frames_per_segment != report.protocol.sample_frames)
        {
            reason = "invalid-environment-or-protocol";
            return false;
        }
        const uint64_t rounds = static_cast<uint64_t>(report.protocol.abba_blocks) * 2ull;
        const uint64_t expected_frames = rounds * report.protocol.sample_frames;
        if (!report.baseline.valid || !report.candidate.valid ||
            report.baseline.frame_count != expected_frames ||
            report.candidate.frame_count != expected_frames ||
            report.baseline.round_count != rounds ||
            report.candidate.round_count != rounds ||
            report.raw_sample_count != expected_frames * 2ull)
        {
            reason = "incomplete-or-mismatched-samples";
            return false;
        }

        hgl::io::OpenFileInputStream input(hgl::ToOSString(report.raw_stream_path.c_str()));
        if (!input)
        {
            reason = "raw-stream-unreadable";
            return false;
        }

        ManagedArray<BenchmarkRound> baseline_rounds;
        ManagedArray<BenchmarkRound> candidate_rounds;
        BenchmarkTelemetrySummary recomputed_baseline_telemetry;
        BenchmarkTelemetrySummary recomputed_candidate_telemetry;
        for (uint64_t r = 0; r < rounds; ++r)
        {
            baseline_rounds.Create();
            candidate_rounds.Create();
        }
        ValueArray<uint32_t> segment_frames;
        segment_frames.Reserve(static_cast<int>(report.protocol.abba_blocks) * 4);
        for (uint64_t i = 0; i < static_cast<uint64_t>(report.protocol.abba_blocks) * 4ull; ++i)
            segment_frames.Add(0u);

        char line[1024];
        int line_len = 0;
        uint64_t line_no = 0;
        uint64_t sample_lines = 0;
        bool parsed_header = false;
        bool invalid = false;
        char chunk[4096];
        int64 chunk_read = 0;
        while (!invalid && (chunk_read = input->Read(chunk, sizeof(chunk))) > 0)
        {
            for (int64 i = 0; i < chunk_read && !invalid; ++i)
            {
                const char ch = chunk[i];
                if (ch != '\n')
                {
                    if (line_len >= static_cast<int>(sizeof(line) - 1))
                    {
                        invalid = true;
                        break;
                    }
                    line[line_len++] = ch;
                    continue;
                }
                line[line_len] = 0;
                ++line_no;
                const char *cursor = line;
                const char *token = nullptr;
                int token_len = 0;
                if (!benchmark_raw_detail::NextRawToken(cursor, token, token_len))
                {
                    line_len = 0;
                    continue;
                }
                if (!parsed_header)
                {
                    uint64_t version = 0, run_id = 0, frames = 0, blocks = 0;
                    const char *scenario_token = nullptr;
                    int scenario_len = 0;
                    if (!benchmark_raw_detail::RawTokenEq(token, token_len, "ULREBENCH") ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, version) || version != 1 ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, run_id) ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, frames) ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, blocks) ||
                        !benchmark_raw_detail::NextRawToken(cursor, scenario_token, scenario_len) ||
                        run_id != report.run_id || frames != report.scenario.frames_per_segment ||
                        blocks != report.protocol.abba_blocks ||
                        !benchmark_raw_detail::RawTokenEq(scenario_token, scenario_len,
                                                          report.scenario.name.c_str()))
                    {
                        invalid = true;
                        break;
                    }
                    parsed_header = true;
                }
                else if (benchmark_raw_detail::RawTokenEq(token, token_len, "S"))
                {
                    uint64_t variant = 0, block = 0, ordinal = 0, frame_index = 0,
                             duration_ns = 0, state = 0;
                    uint64_t telemetry[14] = {};
                    uint32_t telemetry_count = 0;
                    if (!benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, variant) ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, block) ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, ordinal) ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, frame_index) ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, duration_ns) ||
                        !benchmark_raw_detail::NextRawToken(cursor, token, token_len) ||
                        !benchmark_raw_detail::ParseRawU64(token, token_len, state) ||
                        block >= report.protocol.abba_blocks || ordinal >= 4 ||
                        frame_index >= report.protocol.sample_frames ||
                        state != static_cast<uint64>(SampleState::Complete) ||
                        duration_ns > 0x1FFFFFFFFFFFFFull)
                    {
                        invalid = true;
                        break;
                    }
                    const uint64_t expected_variant = (ordinal == 0 || ordinal == 3) ? 0u : 1u;
                    if (variant != expected_variant)
                    {
                        invalid = true;
                        break;
                    }
                    while (benchmark_raw_detail::NextRawToken(cursor, token, token_len))
                    {
                        uint64_t value = 0;
                        if (telemetry_count >= 14u ||
                            !benchmark_raw_detail::ParseRawU64(token, token_len, value))
                        {
                            invalid = true;
                            break;
                        }
                        telemetry[telemetry_count++] = value;
                    }
                    if (invalid || (telemetry_count != 0u && telemetry_count != 14u))
                    {
                        invalid = true;
                        break;
                    }
                    if (telemetry_count == 14u)
                    {
                        // cpu, gpu, memory, peak memory, build, register-use, record, retire,
                        // tx refs, use slots, index registers/queries/forgets, shared uses.
                        if (report.protocol.require_telemetry &&
                            (telemetry[0] == 0u || telemetry[1] == 0u || telemetry[2] == 0u ||
                             telemetry[3] == 0u || telemetry[9] == 0u || telemetry[13] == 0u))
                        {
                            invalid = true;
                            break;
                        }
                        benchmark_raw_detail::AccumulateTelemetry(
                            variant == 0u ? recomputed_baseline_telemetry : recomputed_candidate_telemetry,
                            telemetry);
                    }
                    else if (report.protocol.require_telemetry)
                    {
                        invalid = true;
                        break;
                    }
                    const uint64_t segment_index = block * 4ull + ordinal;
                    if (frame_index != segment_frames[static_cast<int>(segment_index)])
                    {
                        invalid = true;
                        break;
                    }
                    ++segment_frames[static_cast<int>(segment_index)];
                    const uint64_t round_index = block * 2ull + (ordinal >= 2 ? 1ull : 0ull);
                    BenchmarkRound *round = variant == 0
                        ? baseline_rounds[static_cast<int>(round_index)]
                        : candidate_rounds[static_cast<int>(round_index)];
                    round->frames.Add(static_cast<double>(duration_ns));
                    ++sample_lines;
                }
                else
                {
                    invalid = true;
                }
                line_len = 0;
            }
        }
        if (invalid || !parsed_header ||
            sample_lines != report.raw_sample_count)
        {
            reason = "raw-stream-invalid";
            return false;
        }
        for (int i = 0; i < segment_frames.GetCount(); ++i)
        {
            if (segment_frames[i] != report.protocol.sample_frames)
            {
                reason = "raw-stream-invalid";
                return false;
            }
        }

        const BenchmarkSummary recomputed_baseline = SummarizeBenchmark(baseline_rounds);
        const BenchmarkSummary recomputed_candidate = SummarizeBenchmark(candidate_rounds);
        if (!benchmark_raw_detail::RawSummaryEqual(recomputed_baseline, report.baseline) ||
            !benchmark_raw_detail::RawSummaryEqual(recomputed_candidate, report.candidate))
        {
            reason = "recompute-mismatch";
            return false;
        }
        if ((report.protocol.require_telemetry || report.baseline_telemetry.valid ||
             report.candidate_telemetry.valid) &&
            (!recomputed_baseline_telemetry.valid || !recomputed_candidate_telemetry.valid ||
             !benchmark_raw_detail::RawTelemetryEqual(recomputed_baseline_telemetry,
                                                       report.baseline_telemetry) ||
             !benchmark_raw_detail::RawTelemetryEqual(recomputed_candidate_telemetry,
                                                       report.candidate_telemetry) ||
             recomputed_baseline_telemetry.frames != report.protocol.abba_blocks * 2ull * report.protocol.sample_frames ||
             recomputed_candidate_telemetry.frames != report.protocol.abba_blocks * 2ull * report.protocol.sample_frames))
        {
            reason = "recompute-mismatch";
            return false;
        }
        const BenchmarkComparison recomputed = CompareBenchmarks(recomputed_baseline, recomputed_candidate);
        if (recomputed.conclusion != report.comparison.conclusion ||
            recomputed.reason != report.comparison.reason ||
            !benchmark_raw_detail::RawNearlyEqual(recomputed.median_improvement_percent,
                                                  report.comparison.median_improvement_percent) ||
            !benchmark_raw_detail::RawNearlyEqual(recomputed.p95_improvement_percent,
                                                  report.comparison.p95_improvement_percent) ||
            !benchmark_raw_detail::RawNearlyEqual(recomputed.p99_regression_percent,
                                                  report.comparison.p99_regression_percent) ||
            recomputed.ci_non_overlap != report.comparison.ci_non_overlap ||
            recomputed.direction_correct != report.comparison.direction_correct ||
            recomputed.sample_valid != report.comparison.sample_valid)
        {
            reason = "recompute-mismatch";
            return false;
        }
        return true;
    }

    inline BenchmarkReportWriteStatus WriteBenchmarkReport(const BenchmarkReport &report,
                                                            IBenchmarkReportSink &sink)
    {
        AnsiString reason;
        if (report.schema_version != kBenchmarkReportSchemaVersion)
            return BenchmarkReportWriteStatus::InvalidSchema;
        if (!report.baseline.valid || !report.candidate.valid)
            return BenchmarkReportWriteStatus::EmptyReport;
        if (!report.raw_stream_complete)
            return BenchmarkReportWriteStatus::IncompleteRawStream;
        if (!VerifyBenchmarkReport(report, reason))
        {
            if (reason == "recompute-mismatch")
                return BenchmarkReportWriteStatus::RecomputeMismatch;
            if (reason == "incomplete-raw-stream" || reason == "raw-stream-unreadable" ||
                reason == "raw-stream-invalid")
                return BenchmarkReportWriteStatus::IncompleteRawStream;
            if (reason == "empty-or-missing-report-data")
                return BenchmarkReportWriteStatus::EmptyReport;
            return BenchmarkReportWriteStatus::InvalidSchema;
        }

        AnsiString json;
        json += "{\"schema_version\":";
        json += AnsiString::numberOf(report.schema_version);
        json += ",\"run_id\":";
        json += AnsiString::numberOf(static_cast<uint64_t>(report.run_id));
        json += ",\"raw_stream\":\"";
        AppendJsonEscaped(json, report.raw_stream_path);
        json += "\",\"raw_samples\":";
        json += AnsiString::numberOf(static_cast<uint64_t>(report.raw_sample_count));
        json += ",\"raw_complete\":";
        json += report.raw_stream_complete ? "true" : "false";
        json += ",\"scenario\":\"";
        AppendJsonEscaped(json, report.scenario.name);
        json += "\",\"environment\":{\"build\":\"";
        AppendJsonEscaped(json, report.environment.build);
        json += "\",\"device\":\"";
        AppendJsonEscaped(json, report.environment.device);
        json += "\",\"driver\":\"";
        AppendJsonEscaped(json, report.environment.driver);
        json += "\",\"width\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.environment.width));
        json += ",\"height\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.environment.height));
        json += ",\"frame_rate_limit\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.environment.frame_rate_limit));
        json += ",\"random_seed\":";
        json += AnsiString::numberOf(static_cast<uint64_t>(report.environment.random_seed));
        json += ",\"profile_version\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.environment.version));
        json += "},\"protocol\":{\"abba_blocks\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.protocol.abba_blocks));
        json += ",\"warmup_frames\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.protocol.warmup_frames));
        json += ",\"sample_frames\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.protocol.sample_frames));
        json += ",\"max_failed_blocks\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.protocol.max_failed_blocks));
        json += ",\"scenario_frames_per_segment\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.scenario.frames_per_segment));
        json += "}";
        json += ",\"conclusion\":\"";
        json += report.comparison.conclusion == BenchmarkConclusion::Pass ? "Pass" :
                report.comparison.conclusion == BenchmarkConclusion::Fail ? "Fail" : "Insufficient";
        json += "\",\"reason\":\"";
        AppendJsonEscaped(json, report.comparison.reason);
        json += "\",\"baseline\":{\"mean\":";
        json += BenchmarkNumber(report.baseline.mean_of_round_means);
        json += ",\"ci_low\":";
        json += BenchmarkNumber(report.baseline.ci95_low);
        json += ",\"ci_high\":";
        json += BenchmarkNumber(report.baseline.ci95_high);
        json += ",\"median\":";
        json += BenchmarkNumber(report.baseline.median);
        json += ",\"p95\":";
        json += BenchmarkNumber(report.baseline.p95);
        json += ",\"p99\":";
        json += BenchmarkNumber(report.baseline.p99);
        json += ",\"frames\":";
        json += AnsiString::numberOf(static_cast<uint64_t>(report.baseline.frame_count));
        json += ",\"rounds\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.baseline.round_count));
        json += "},\"candidate\":{\"mean\":";
        json += BenchmarkNumber(report.candidate.mean_of_round_means);
        json += ",\"ci_low\":";
        json += BenchmarkNumber(report.candidate.ci95_low);
        json += ",\"ci_high\":";
        json += BenchmarkNumber(report.candidate.ci95_high);
        json += ",\"median\":";
        json += BenchmarkNumber(report.candidate.median);
        json += ",\"p95\":";
        json += BenchmarkNumber(report.candidate.p95);
        json += ",\"p99\":";
        json += BenchmarkNumber(report.candidate.p99);
        json += ",\"frames\":";
        json += AnsiString::numberOf(static_cast<uint64_t>(report.candidate.frame_count));
        json += ",\"rounds\":";
        json += AnsiString::numberOf(static_cast<uint32_t>(report.candidate.round_count));
        json += "},\"telemetry\":{\"required\":";
        json += report.protocol.require_telemetry ? "true" : "false";
        const auto append_telemetry = [&](const char *name, const BenchmarkTelemetrySummary &t)
        {
            json += ",\"";
            json += name;
            json += "\":{\"valid\":";
            json += t.valid ? "true" : "false";
            json += ",\"frames\":";
            json += AnsiString::numberOf(t.frames);
            json += ",\"cpu_ns_total\":";
            json += AnsiString::numberOf(t.cpu_ns_total);
            json += ",\"gpu_ns_total\":";
            json += AnsiString::numberOf(t.gpu_ns_total);
            json += ",\"build_ns_total\":";
            json += AnsiString::numberOf(t.build_ns_total);
            json += ",\"register_use_ns_total\":";
            json += AnsiString::numberOf(t.register_use_ns_total);
            json += ",\"record_ns_total\":";
            json += AnsiString::numberOf(t.record_ns_total);
            json += ",\"retire_ns_total\":";
            json += AnsiString::numberOf(t.retire_ns_total);
            json += ",\"memory_bytes_max\":";
            json += AnsiString::numberOf(t.memory_bytes_max);
            json += ",\"peak_memory_bytes_max\":";
            json += AnsiString::numberOf(t.peak_memory_bytes_max);
            json += ",\"use_active_slots_max\":";
            json += AnsiString::numberOf(t.use_active_slots_max);
            json += ",\"tx_refs_active_max\":";
            json += AnsiString::numberOf(t.tx_refs_active_max);
            json += ",\"index_registers_total\":";
            json += AnsiString::numberOf(t.index_registers_total);
            json += ",\"index_queries_total\":";
            json += AnsiString::numberOf(t.index_queries_total);
            json += ",\"index_forgets_total\":";
            json += AnsiString::numberOf(t.index_forgets_total);
            json += ",\"shared_use_requests_total\":";
            json += AnsiString::numberOf(t.shared_use_requests_total);
            json += "}";
        };
        append_telemetry("baseline", report.baseline_telemetry);
        append_telemetry("candidate", report.candidate_telemetry);
        json += "}}";
        if (json.IsEmpty() || !sink.Write(json))
            return BenchmarkReportWriteStatus::WriteFailed;
        return BenchmarkReportWriteStatus::Ok;
    }

    inline int BenchmarkReportExitCode(const BenchmarkReportWriteStatus status)
    {
        return status == BenchmarkReportWriteStatus::Ok ? 0 : 2;
    }
}
