#pragma once

#include <hgl/core/ProfileBenchmarkRaw.h>
#include <hgl/core/ProfileBenchmarkReport.h>
#include <hgl/io/FileOutputStream.h>
#include <hgl/type/String.h>

namespace hgl::profile
{
    // Writes the canonical ULREBENCH text stream consumed by VerifyBenchmarkReport.
    class BenchmarkRawTextSink final : public IBenchmarkRawSink
    {
        hgl::io::FileOutputStream *out = nullptr;
        uint32 format_version = kBenchmarkRawFormatVersion;
        bool header_written = false;
        bool failed = false;

        bool WriteLine(const AnsiString &line)
        {
            if (!out || failed)
                return false;
            if (out->Write(line.c_str(), line.Length()) != line.Length() ||
                out->Write("\n", 1) != 1)
            {
                failed = true;
                return false;
            }
            return true;
        }

    public:
        explicit BenchmarkRawTextSink(const AnsiString &filename,
                                      const uint32 requested_format_version = kBenchmarkRawFormatVersion)
            : format_version(requested_format_version)
        {
            out = hgl::io::CreateFileOutputStream(hgl::ToOSString(filename.c_str()));
            if (!out || (format_version != 1u && format_version != kBenchmarkRawFormatVersion))
                failed = true;
        }

        ~BenchmarkRawTextSink() override { Close(); }

        BenchmarkRawTextSink(const BenchmarkRawTextSink &) = delete;
        BenchmarkRawTextSink &operator=(const BenchmarkRawTextSink &) = delete;

        void Close()
        {
            delete out;
            out = nullptr;
        }

        bool IsOpen() const { return out != nullptr && !failed; }

        bool WriteHeader(const BenchmarkRawHeader &header) override
        {
            if (header_written || header.run_id == 0 || header.scenario.frames_per_segment == 0 ||
                header.protocol.abba_blocks == 0)
                return false;
            if (format_version == 2u &&
                (header.scenario.name.IsEmpty() || header.environment.build.IsEmpty() ||
                 header.environment.device.IsEmpty() || header.environment.driver.IsEmpty()))
                return false;
            AnsiString line("ULREBENCH ");
            line += AnsiString::numberOf(format_version);
            line += " ";
            line += AnsiString::numberOf(static_cast<uint64_t>(header.run_id));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(header.scenario.frames_per_segment));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(header.protocol.abba_blocks));
            line += " ";
            line += format_version == 2u
                ? EncodeBenchmarkRawHex(header.scenario.name) : header.scenario.name;
            if (!WriteLine(line))
                return false;

            if (format_version == 2u)
            {
                const BenchmarkEnvironment &env = header.environment;
                if (!WriteLine(AnsiString("M build ") + EncodeBenchmarkRawHex(env.build)) ||
                    !WriteLine(AnsiString("M device ") + EncodeBenchmarkRawHex(env.device)) ||
                    !WriteLine(AnsiString("M driver ") + EncodeBenchmarkRawHex(env.driver)))
                    return false;

                AnsiString viewport("M viewport ");
                viewport += AnsiString::numberOf(static_cast<uint32_t>(env.width)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.height)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.frame_rate_limit)) + " " +
                    AnsiString::numberOf(static_cast<uint64_t>(env.random_seed));
                if (!WriteLine(viewport))
                    return false;

                AnsiString profile("M profile ");
                profile += AnsiString::numberOf(static_cast<uint32_t>(env.version)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.level)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.filter.module_mask)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.filter.element_mask)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.filter.stage_mask)) + " " +
                    AnsiString::numberOf(static_cast<uint64_t>(env.profile.filter.frame_begin)) + " " +
                    AnsiString::numberOf(static_cast<uint64_t>(env.profile.filter.frame_end)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.filter.cpu ? 1u : 0u)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.filter.gpu ? 1u : 0u)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.filter.resource ? 1u : 0u)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.budget.max_cpu_spans_per_frame)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.budget.max_gpu_spans_per_frame)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.budget.max_values_per_frame)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.budget.max_pending_frames)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.budget.max_history_frames)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(env.profile.dictionary_version));
                if (!WriteLine(profile))
                    return false;

                const BenchmarkProtocol &p = header.protocol;
                AnsiString protocol("M protocol ");
                protocol += AnsiString::numberOf(static_cast<uint32_t>(p.abba_blocks)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(p.warmup_frames)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(p.sample_frames)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(p.max_failed_blocks)) + " " +
                    AnsiString::numberOf(static_cast<uint64_t>(p.max_segment_ns)) + " " +
                    AnsiString::numberOf(static_cast<uint64_t>(p.cancelled_flag)) + " " +
                    AnsiString::numberOf(static_cast<uint32_t>(p.require_telemetry ? 1u : 0u));
                if (!WriteLine(protocol))
                    return false;
            }
            header_written = true;
            return true;
        }

        bool FlushHeader() override { return out && header_written && !failed; }

        bool BeginSegment(const BenchmarkRawSegment &segment) override
        {
            if (!out || !header_written || failed || segment.run_id == 0 ||
                segment.segment >= 4u || segment.expected_frames == 0)
                return false;
            if (format_version == 1u)
                return true;
            AnsiString line("B ");
            line += AnsiString::numberOf(static_cast<uint32_t>(segment.block)) + " " +
                AnsiString::numberOf(static_cast<uint32_t>(segment.segment)) + " " +
                AnsiString::numberOf(static_cast<uint32_t>(segment.variant.value)) + " " +
                AnsiString::numberOf(static_cast<uint32_t>(segment.expected_frames)) + " " +
                EncodeBenchmarkRawHex(segment.variant.name);
            return WriteLine(line);
        }

        bool WriteSample(const BenchmarkRawSegment &segment, const BenchmarkSample &sample) override
        {
            if (!out || !header_written || failed || sample.segment_frame >= segment.expected_frames ||
                sample.status.state != SampleState::Complete)
                return false;
            AnsiString line("S ");
            line += AnsiString::numberOf(static_cast<uint32_t>(segment.variant.value));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(segment.block));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(segment.segment));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(sample.segment_frame));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint64_t>(sample.wall_ns));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(sample.status.state));
            const bool telemetry_complete =
                sample.telemetry_state == BenchmarkTelemetryState::Complete;
            if (format_version == 2u)
            {
                if (sample.telemetry_state != BenchmarkTelemetryState::Missing &&
                    sample.telemetry_state != BenchmarkTelemetryState::Complete &&
                    sample.telemetry_state != BenchmarkTelemetryState::Error)
                    return false;
                line += " ";
                line += AnsiString::numberOf(static_cast<uint32_t>(sample.status.reason));
                line += " ";
                line += AnsiString::numberOf(static_cast<uint32_t>(sample.telemetry_state));
                line += " ";
                line += AnsiString::numberOf(static_cast<uint32_t>(sample.telemetry_flags));
                line += " ";
                line += AnsiString::numberOf(static_cast<uint32_t>(telemetry_complete ? 14u : 0u));
            }
            if (telemetry_complete)
            {
                const uint64_t telemetry[] = {
                    sample.cpu_ns, sample.gpu_ns, sample.process_private_bytes,
                    sample.process_peak_working_set_bytes,
                    sample.build_ns, sample.register_use_ns, sample.record_ns, sample.retire_ns,
                    sample.tx_refs_active, sample.use_active_slots, sample.index_registers,
                    sample.index_queries, sample.index_forgets, sample.shared_use_requests
                };
                for (uint64_t value : telemetry)
                {
                    line += " ";
                    line += AnsiString::numberOf(value);
                }
            }
            return WriteLine(line);
        }

        bool EndSegment(const BenchmarkRawSegment &segment) override
        {
            if (!out || !header_written || failed)
                return false;
            if (format_version == 1u)
                return true;
            AnsiString line("E ");
            line += AnsiString::numberOf(static_cast<uint32_t>(segment.block)) + " " +
                AnsiString::numberOf(static_cast<uint32_t>(segment.segment)) + " " +
                AnsiString::numberOf(static_cast<uint32_t>(segment.variant.value)) + " " +
                AnsiString::numberOf(static_cast<uint32_t>(segment.declared_frames)) + " " +
                (segment.failed ? "1" : "0");
            return WriteLine(line);
        }

        bool Flush() override
        {
            // FileOutputStream writes synchronously; a closed or failed stream is not flushed.
            return out && header_written && !failed;
        }
    };

    // Writes the versioned JSON document returned by WriteBenchmarkReport.
    class BenchmarkReportFileSink final : public IBenchmarkReportSink
    {
        hgl::io::FileOutputStream *out = nullptr;

    public:
        explicit BenchmarkReportFileSink(const AnsiString &filename)
        {
            out = hgl::io::CreateFileOutputStream(hgl::ToOSString(filename.c_str()));
        }

        ~BenchmarkReportFileSink() override
        {
            delete out;
            out = nullptr;
        }

        BenchmarkReportFileSink(const BenchmarkReportFileSink &) = delete;
        BenchmarkReportFileSink &operator=(const BenchmarkReportFileSink &) = delete;

        bool IsOpen() const { return out != nullptr; }

        bool Write(const AnsiString &document) override
        {
            return out && out->Write(document.c_str(), document.Length()) == document.Length() &&
                   out->Write("\n", 1) == 1;
        }
    };
}
