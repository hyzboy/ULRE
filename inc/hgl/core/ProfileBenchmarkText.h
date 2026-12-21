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
        explicit BenchmarkRawTextSink(const AnsiString &filename)
        {
            out = hgl::io::CreateFileOutputStream(hgl::ToOSString(filename.c_str()));
            if (!out)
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
            AnsiString line("ULREBENCH 1 ");
            line += AnsiString::numberOf(static_cast<uint64_t>(header.run_id));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(header.scenario.frames_per_segment));
            line += " ";
            line += AnsiString::numberOf(static_cast<uint32_t>(header.protocol.abba_blocks));
            line += " ";
            line += header.scenario.name;
            if (!WriteLine(line))
                return false;
            header_written = true;
            return true;
        }

        bool FlushHeader() override { return out && header_written && !failed; }

        bool BeginSegment(const BenchmarkRawSegment &segment) override
        {
            return out && header_written && !failed && segment.run_id != 0 &&
                   segment.segment < 4u;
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
            if (sample.telemetry_present)
            {
                const uint64_t telemetry[] = {
                    sample.cpu_ns, sample.gpu_ns, sample.memory_bytes, sample.peak_memory_bytes,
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

        bool EndSegment(const BenchmarkRawSegment &) override { return out && header_written && !failed; }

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
