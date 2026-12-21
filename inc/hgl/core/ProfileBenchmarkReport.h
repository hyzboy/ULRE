#pragma once

#include <hgl/core/ProfileBenchmarkCompare.h>
#include <stdio.h>

namespace hgl::profile
{
    constexpr uint32_t kBenchmarkReportSchemaVersion = 1;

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
        const BenchmarkComparison recomputed = CompareBenchmarks(report.baseline, report.candidate);
        if (recomputed.conclusion != report.comparison.conclusion ||
            recomputed.reason != report.comparison.reason)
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
        if (report.baseline.valid != report.candidate.valid ||
            (report.baseline.valid && (!report.baseline.valid || !report.candidate.valid)))
            return BenchmarkReportWriteStatus::EmptyReport;
        if (!VerifyBenchmarkReport(report, reason))
        {
            if (reason == "recompute-mismatch")
                return BenchmarkReportWriteStatus::RecomputeMismatch;
            if (report.run_id == 0 || report.raw_stream_path.IsEmpty() || report.raw_sample_count == 0)
                return BenchmarkReportWriteStatus::EmptyReport;
            return BenchmarkReportWriteStatus::InvalidSchema;
        }
        if (!report.raw_stream_complete)
            return BenchmarkReportWriteStatus::IncompleteRawStream;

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
        json += "\",\"conclusion\":\"";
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
        json += "},\"candidate\":{\"mean\":";
        json += BenchmarkNumber(report.candidate.mean_of_round_means);
        json += ",\"ci_low\":";
        json += BenchmarkNumber(report.candidate.ci95_low);
        json += ",\"ci_high\":";
        json += BenchmarkNumber(report.candidate.ci95_high);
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
