#pragma once

#include <hgl/core/ProfilePolicy.h>
#include <hgl/type/String.h>

namespace hgl::profile
{
    struct BenchmarkEnvironment
    {
        AnsiString build;
        AnsiString device;
        AnsiString driver;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t frame_rate_limit = 0;
        uint64_t random_seed = 0;
        ProfilePolicy profile;
        uint32_t version = 1;
    };

    struct BenchmarkScenario
    {
        AnsiString name;
        uint32_t frames_per_segment = 0;
    };

    struct BenchmarkVariant
    {
        AnsiString name;
        uint32_t value = 0;
    };

    struct BenchmarkProtocol
    {
        uint32_t abba_blocks = 15;
        uint32_t warmup_frames = 30;
        uint32_t sample_frames = 300;
        uint32_t max_failed_blocks = 0;
        uint64_t max_segment_ns = 0;
        uint64_t cancelled_flag = 0;
        bool require_telemetry = false; ///< F7 正式采集要求每帧完整 CPU/GPU/内存/用途/事务/索引/共享遥测
    };

    enum class BenchmarkSegmentStatus : uint8_t
    {
        Complete, Failed, TimedOut, Cancelled, Rejected
    };

    struct BenchmarkSegment
    {
        BenchmarkSegmentStatus status = BenchmarkSegmentStatus::Rejected;
        uint64_t block = 0;
        uint64_t segment = 0;
        BenchmarkVariant variant;
        uint32_t frames = 0;
        SampleStatus sample_status;
    };

    class IBenchmarkDriver
    {
    public:
        virtual ~IBenchmarkDriver() = default;
        virtual bool Prepare(const BenchmarkEnvironment &env, const BenchmarkScenario &scenario,
                             const BenchmarkVariant &variant) = 0;
        virtual BenchmarkSegmentStatus Run(const BenchmarkEnvironment &env, const BenchmarkScenario &scenario,
                                           const BenchmarkVariant &variant, uint32_t warmup_frames,
                                           uint32_t sample_frames, uint32_t &out_frames) = 0;
        /// @return false = drain/收尾证据缺失或失败；该段必须作废并按整块重试规则处理。
        virtual bool Drain(const BenchmarkEnvironment &env, const BenchmarkVariant &variant) = 0;
        virtual bool Teardown(const BenchmarkEnvironment &env, const BenchmarkVariant &variant) = 0;
        virtual void Cancel() = 0;
    };

    struct BenchmarkRunResult
    {
        bool valid = false;
        uint32_t completed_segments = 0;
        uint32_t failed_segments = 0;
        uint32_t aborted_blocks = 0;
        uint32_t attempted_segments = 0;
        uint32_t valid_blocks = 0;
        uint32_t failed_blocks = 0;
        uint32_t truncated_segments = 0;
        AnsiString reason;
    };

    // Runs ABBA order per block: A,B,B,A. Every segment has prepare -> warmup/sample -> drain -> teardown.
    // The driver owns platform work; this layer only validates protocol and preserves per-segment identity.
    inline BenchmarkRunResult RunBenchmarkABBA(IBenchmarkDriver &driver, const BenchmarkEnvironment &env,
                                               const BenchmarkScenario &scenario, const BenchmarkVariant &a,
                                               const BenchmarkVariant &b, const BenchmarkProtocol &protocol,
                                               BenchmarkSegment *out_segments = nullptr,
                                               uint32_t max_segments = 0)
    {
        BenchmarkRunResult result;
        if (!env.profile.IsValid() || env.build.IsEmpty() || env.device.IsEmpty() ||
            env.driver.IsEmpty() || env.width == 0 || env.height == 0 ||
            scenario.frames_per_segment != protocol.sample_frames ||
            protocol.abba_blocks == 0 || protocol.sample_frames == 0 || protocol.warmup_frames > 0xFFFFFFFFu ||
            protocol.abba_blocks > 0xFFFFFFFFu / 4u)
        {
            result.reason = "invalid-protocol";
            return result;
        }
        const BenchmarkVariant *order[4] = {&a, &b, &b, &a};
        uint64_t block_attempt = 0;
        while (result.valid_blocks < protocol.abba_blocks)
        {
            bool block_complete = true;
            for (uint32_t ordinal = 0; ordinal < 4; ++ordinal)
            {
                if (protocol.cancelled_flag != 0)
                {
                    driver.Cancel();
                    result.aborted_blocks = protocol.abba_blocks - result.valid_blocks;
                    result.reason = "cancelled";
                    return result;
                }
                const BenchmarkVariant &variant = *order[ordinal];
                BenchmarkSegment segment;
                segment.block = block_attempt;
                segment.segment = ordinal;
                segment.variant = variant;
                bool prepared = driver.Prepare(env, scenario, variant);
                if (!prepared)
                {
                    segment.status = BenchmarkSegmentStatus::Failed;
                    segment.sample_status = {SampleState::Error, SampleReason::BackendError};
                }
                else
                {
                    uint32_t frames = 0;
                    segment.status = driver.Run(env, scenario, variant, protocol.warmup_frames,
                                                protocol.sample_frames, frames);
                    segment.frames = frames;
                    if (segment.status == BenchmarkSegmentStatus::Complete &&
                        frames != protocol.sample_frames)
                    {
                        segment.status = BenchmarkSegmentStatus::Failed;
                        segment.sample_status = {SampleState::Partial, SampleReason::Capacity};
                    }
                    else if (segment.status != BenchmarkSegmentStatus::Complete)
                    {
                        segment.sample_status = {SampleState::Dropped,
                            segment.status == BenchmarkSegmentStatus::TimedOut ? SampleReason::Unavailable :
                            segment.status == BenchmarkSegmentStatus::Cancelled ? SampleReason::Cancelled :
                            SampleReason::BackendError};
                    }
                }
                const bool drained = driver.Drain(env, variant);
                const bool torn_down = driver.Teardown(env, variant);
                if (segment.status == BenchmarkSegmentStatus::Complete &&
                    (!drained || !torn_down))
                {
                    segment.status = BenchmarkSegmentStatus::Failed;
                    segment.sample_status = {SampleState::Error, SampleReason::BackendError};
                }
                if (segment.status != BenchmarkSegmentStatus::Complete)
                {
                    ++result.failed_segments;
                    block_complete = false;
                }

                // Preserve every attempted segment, including failures, in attempt order.
                if (out_segments && result.attempted_segments < max_segments)
                    out_segments[result.attempted_segments] = segment;
                else if (out_segments)
                    ++result.truncated_segments;
                ++result.attempted_segments;
                if (segment.status == BenchmarkSegmentStatus::Complete)
                    ++result.completed_segments;

                if (!block_complete && protocol.max_failed_blocks == 0)
                {
                    result.aborted_blocks = protocol.abba_blocks - result.valid_blocks;
                    result.reason = "segment-failed";
                    return result;
                }
            }

            if (block_complete)
            {
                ++result.valid_blocks;
            }
            else
            {
                ++result.failed_blocks;
                if (result.failed_blocks > protocol.max_failed_blocks)
                {
                    result.reason = "failed-blocks-exceeded";
                    return result;
                }
                // A failed block is not usable evidence. Repeat the whole A,B,B,A block
                // so the balanced design and the required number of valid samples remain intact.
            }
            ++block_attempt;
        }
        result.valid = result.valid_blocks == protocol.abba_blocks &&
                       result.failed_blocks <= protocol.max_failed_blocks;
        result.reason = result.valid ? "ok" : "failed-blocks-exceeded";
        return result;
    }
}
