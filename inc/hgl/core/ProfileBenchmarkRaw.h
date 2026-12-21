#pragma once

#include <hgl/core/ProfileBenchmark.h>
#include <hgl/core/ProfileStream.h>

namespace hgl::profile
{
    constexpr uint32 kBenchmarkRawFormatVersion = 2u;

    // Version 2 encodes free-form environment/scenario/variant strings as hex tokens so
    // spaces and control characters cannot alter line structure. Legacy v1 lacks metadata,
    // segment begin/end events and global ABBA ordering; it is read-only for compatibility.
    inline AnsiString EncodeBenchmarkRawHex(const AnsiString &value)
    {
        static const char digits[] = "0123456789abcdef";
        AnsiString out;
        for (int i = 0; i < value.Length(); ++i)
        {
            const uint8 byte = static_cast<uint8>(value[i]);
            const char pair[3] = { digits[byte >> 4], digits[byte & 0xfu], 0 };
            out += AnsiString(pair);
        }
        return out;
    }

    inline bool DecodeBenchmarkRawHex(const char *token, const int length, AnsiString &out)
    {
        out.Clear();
        if (!token || length <= 0 || (length & 1) != 0)
            return false;
        for (int i = 0; i < length; i += 2)
        {
            int value = 0;
            for (int n = 0; n < 2; ++n)
            {
                const char ch = token[i + n];
                int nibble = -1;
                if (ch >= '0' && ch <= '9')
                    nibble = ch - '0';
                else if (ch >= 'a' && ch <= 'f')
                    nibble = ch - 'a' + 10;
                else if (ch >= 'A' && ch <= 'F')
                    nibble = ch - 'A' + 10;
                if (nibble < 0)
                {
                    out.Clear();
                    return false;
                }
                value = (value << 4) | nibble;
            }
            if (value == 0)
            {
                out.Clear();
                return false;
            }
            const char single[2] = { static_cast<char>(value), 0 };
            out += AnsiString(single);
        }
        return true;
    }

    enum class BenchmarkTelemetryState : uint8
    {
        Missing = 0,  ///< 未采集；数值字段不参与统计
        Complete,     ///< 14 个字段均可用（合法零值仍是 Complete）
        Error         ///< 采集失败；保留失败证据但不得进入正式统计
    };

    constexpr uint32_t kBenchmarkTelemetryFlagTransactionPresent = 1u << 0;

    struct BenchmarkSample
    {
        uint32_t segment_frame = 0;  ///< 0-based frame index within a segment
        FrameKey frame_key;
        uint64_t wall_ns = 0;  ///< 单调墙钟；F7 驱动由微秒时钟换算，分辨率 1000ns
        uint64_t cpu_ns = 0;   ///< 选定 CPU profile scope 之和，不等同完整 CPU 帧时间
        uint64_t gpu_ns = 0;   ///< 该帧 PassExecute GPU 时间
        uint64_t process_private_bytes = 0;             ///< 进程 private bytes，非 GPU 字节
        uint64_t process_peak_working_set_bytes = 0;    ///< 进程历史 working set 峰值
        uint64_t build_ns = 0;
        uint64_t register_use_ns = 0;
        uint64_t record_ns = 0;
        uint64_t retire_ns = 0;
        uint64_t use_active_slots = 0;   ///< 采集时点的命令缓冲用途槽快照
        uint64_t tx_refs_active = 0;     ///< 仅 telemetry_flags 含 TransactionPresent 时有效
        uint64_t index_registers = 0;
        uint64_t index_queries = 0;
        uint64_t index_forgets = 0;
        uint64_t shared_use_requests = 0;
        BenchmarkTelemetryState telemetry_state = BenchmarkTelemetryState::Missing;
        uint32_t telemetry_flags = 0u;
        SampleStatus status;
        uint64_t source_revision = 0;
    };

    struct BenchmarkRawHeader
    {
        uint64_t run_id = 0;
        BenchmarkEnvironment environment;
        BenchmarkScenario scenario;
        BenchmarkProtocol protocol;
    };

    struct BenchmarkRawSegment
    {
        uint64_t run_id = 0;
        uint32_t block = 0;
        uint32_t segment = 0;
        BenchmarkVariant variant;
        uint32_t expected_frames = 0;
        uint32_t declared_frames = 0;
        bool failed = false;
    };

    class IBenchmarkRawSink
    {
    public:
        virtual ~IBenchmarkRawSink() = default;
        virtual bool WriteHeader(const BenchmarkRawHeader &header) = 0;
        virtual bool FlushHeader() = 0;
        virtual bool BeginSegment(const BenchmarkRawSegment &segment) = 0;
        virtual bool WriteSample(const BenchmarkRawSegment &segment, const BenchmarkSample &sample) = 0;
        virtual bool EndSegment(const BenchmarkRawSegment &segment) = 0;
        virtual bool Flush() = 0;
    };

    struct BenchmarkRawStats
    {
        uint64_t written = 0;
        uint64_t duplicate = 0;
        uint64_t out_of_order = 0;
        uint64_t invalid = 0;
        uint64_t rejected = 0;
        uint64_t gaps = 0;
        bool flush_failed = false;
    };

    // Validates and streams samples outside the timer hot path. A frame is written only once
    // at its final revision; duplicate or stale revisions are rejected and counted.
    class BenchmarkRawLogger
    {
        IBenchmarkRawSink *sink = nullptr;
        BenchmarkRawStats stats;
        BenchmarkRawHeader header;
        BenchmarkRawSegment segment;
        bool has_header = false;
        bool active_segment = false;
        uint32_t next_frame = 0;
        uint64_t last_frame_serial = 0;
        FrameKey last_key;
        uint64_t last_revision = 0;

    public:
        explicit BenchmarkRawLogger(IBenchmarkRawSink *output = nullptr) : sink(output) {}

        bool BeginRun(const BenchmarkRawHeader &run_header)
        {
            if (!sink || run_header.run_id == 0)
                return false;
            header = run_header;
            has_header = true;
            active_segment = false;
            if (!sink->WriteHeader(header) || !sink->FlushHeader())
            {
                stats.flush_failed = true;
                return false;
            }
            return true;
        }

        bool BeginSegment(const BenchmarkRawSegment &seg)
        {
            if (!sink || !has_header || active_segment || seg.expected_frames == 0 ||
                seg.run_id != header.run_id)
                return false;
            if (!sink->BeginSegment(seg))
                return false;
            segment = seg;
            active_segment = true;
            next_frame = 0;
            last_frame_serial = 0;
            last_key = {};
            last_revision = 0;
            return true;
        }

        bool Append(const BenchmarkSample &sample)
        {
            if (!sink || !active_segment)
                return false;
            if (sample.segment_frame >= segment.expected_frames || !sample.frame_key.IsValid())
            {
                ++stats.invalid;
                return false;
            }
            if (sample.status.state == SampleState::Pending)
            {
                ++stats.invalid;
                return false;
            }
            if (sample.frame_key == last_key && sample.segment_frame + 1 == next_frame)
            {
                if (sample.source_revision <= last_revision)
                {
                    ++stats.duplicate;
                    return false;
                }
                ++stats.duplicate;
                return false;
            }
            if (sample.segment_frame != next_frame)
            {
                if (sample.segment_frame < next_frame)
                    ++stats.duplicate;
                else
                {
                    stats.gaps += sample.segment_frame - next_frame;
                    ++stats.out_of_order;
                }
                return false;
            }
            if (last_frame_serial != 0 && sample.frame_key.session == last_key.session &&
                sample.frame_key.frame <= last_frame_serial)
            {
                ++stats.out_of_order;
                return false;
            }
            if (!sink->WriteSample(segment, sample))
            {
                ++stats.rejected;
                return false;
            }
            last_key = sample.frame_key;
            last_frame_serial = sample.frame_key.frame;
            last_revision = sample.source_revision;
            next_frame++;
            ++stats.written;
            return true;
        }

        bool EndSegment(const BenchmarkRawSegment &end)
        {
            if (!sink || !active_segment || end.run_id != segment.run_id ||
                end.block != segment.block || end.segment != segment.segment ||
                end.variant.value != segment.variant.value ||
                end.expected_frames != segment.expected_frames ||
                end.declared_frames != next_frame)
            {
                ++stats.rejected;
                return false;
            }
            const uint32_t expected = segment.expected_frames;
            const bool closed_with_evidence = end.failed || next_frame == expected;
            if (!end.failed && next_frame != expected)
            {
                stats.gaps += expected - next_frame;
                ++stats.rejected;
            }
            if (!sink->EndSegment(end))
            {
                ++stats.rejected;
                active_segment = false;
                return false;
            }
            active_segment = false;
            return closed_with_evidence;
        }

        bool Flush()
        {
            if (!sink || !sink->Flush())
            {
                stats.flush_failed = true;
                return false;
            }
            return true;
        }

        const BenchmarkRawStats &Stats() const { return stats; }
        bool IsActive() const { return active_segment; }
    };
}
