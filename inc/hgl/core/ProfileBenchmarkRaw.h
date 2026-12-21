#pragma once

#include <hgl/core/ProfileBenchmark.h>
#include <hgl/core/ProfileStream.h>

namespace hgl::profile
{
    struct BenchmarkSample
    {
        uint32_t segment_frame = 0;  ///< 0-based frame index within a segment
        FrameKey frame_key;
        uint64_t wall_ns = 0;
        uint64_t cpu_ns = 0;
        uint64_t gpu_ns = 0;
        uint64_t memory_bytes = 0;
        uint64_t peak_memory_bytes = 0;
        uint64_t build_ns = 0;
        uint64_t register_use_ns = 0;
        uint64_t record_ns = 0;
        uint64_t retire_ns = 0;
        uint64_t use_active_slots = 0;
        uint64_t tx_refs_active = 0;
        uint64_t index_registers = 0;
        uint64_t index_queries = 0;
        uint64_t index_forgets = 0;
        uint64_t shared_use_requests = 0;
        bool telemetry_present = false;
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
            segment = seg;
            active_segment = true;
            next_frame = 0;
            last_frame_serial = 0;
            last_key = {};
            last_revision = 0;
            return sink->BeginSegment(segment);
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
                end.block != segment.block || end.segment != segment.segment)
                return false;
            const uint32_t expected = end.failed ? next_frame : segment.expected_frames;
            if (!sink->EndSegment(end))
            {
                ++stats.rejected;
                return false;
            }
            if (!end.failed && next_frame != expected)
                stats.gaps += expected - next_frame;
            active_segment = false;
            return true;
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
