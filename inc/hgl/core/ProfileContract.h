#pragma once

#include <hgl/sync/Mutex.h>
#include <hgl/type/DataType.h>
#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>

namespace hgl::profile
{
    struct FrameKey
    {
        uint64 session = 0;
        uint64 frame = 0;

        constexpr bool IsValid() const { return session != 0 && frame != 0; }
        constexpr bool operator==(const FrameKey &other) const
        {
            return session == other.session && frame == other.frame;
        }
    };

    struct FrameSource
    {
        uint64 world = 0;
        uint64 world_frame = 0;
        uint64 device_generation = 0;
    };

    // One sequence per capture session, shared by all frame producers via the owning coordinator.
    class FrameKeySequence
    {
        static uint64 AllocateSession()
        {
            static Mutex mutex;
            static uint64 last_session = 0;
            MutexLock lock(&mutex);
            return last_session == UINT64_MAX ? 0 : ++last_session;
        }

        const uint64 session = AllocateSession();
        uint64 last_frame = 0;

    public:
        FrameKeySequence() = default;
        FrameKeySequence(const FrameKeySequence &) = delete;
        FrameKeySequence &operator=(const FrameKeySequence &) = delete;

        // Single writer. Invalid on exhaustion; never wraps or reuses a key.
        [[nodiscard]] FrameKey Next()
        {
            if (!session || last_frame == UINT64_MAX)
                return {};
            return {session, ++last_frame};
        }
    };

    using MetricID = uint32;

    enum class MetricKind : uint8 { Duration, Counter, Gauge, Peak };
    enum class MetricUnit : uint8 { Nanoseconds, Count, Bytes };
    enum class MetricAggregate : uint8 { Sum, Last, Max };

    struct MetricDefinition
    {
        AnsiString name;
        MetricKind kind = MetricKind::Counter;
        MetricUnit unit = MetricUnit::Count;
        MetricAggregate aggregate = MetricAggregate::Sum;

        bool IsValid() const
        {
            if (name.IsEmpty())
                return false;
            if (kind == MetricKind::Duration)
                return unit == MetricUnit::Nanoseconds && aggregate == MetricAggregate::Sum;
            if (unit != MetricUnit::Count && unit != MetricUnit::Bytes)
                return false;
            switch (kind)
            {
                case MetricKind::Counter: return aggregate == MetricAggregate::Sum;
                case MetricKind::Gauge:   return aggregate == MetricAggregate::Last;
                case MetricKind::Peak:    return aggregate == MetricAggregate::Max;
                default:                 return false;
            }
        }
    };

    enum class RegistrationStatus : uint8 { Added, Existing, Invalid, Conflict, Frozen, Full };

    struct RegistrationResult
    {
        RegistrationStatus status;
        MetricID id = 0;
    };

    // Cold path, single writer. Publish the frozen dictionary before sharing it with readers.
    class ProfileRegistry
    {
        UnorderedMap<MetricID, MetricDefinition> definitions;
        const int capacity;
        bool frozen = false;

    public:
        explicit ProfileRegistry(int max_metrics) : capacity(max_metrics) {}
        ProfileRegistry(const ProfileRegistry &) = delete;
        ProfileRegistry &operator=(const ProfileRegistry &) = delete;

        [[nodiscard]] RegistrationResult Register(const MetricDefinition &definition)
        {
            if (!definition.IsValid())
                return {RegistrationStatus::Invalid};

            for (const auto &entry : definitions)
            {
                const MetricDefinition &existing = entry.second;
                if (existing.name != definition.name)
                    continue;
                if (existing.kind != definition.kind || existing.unit != definition.unit ||
                    existing.aggregate != definition.aggregate)
                    return {RegistrationStatus::Conflict};
                return {RegistrationStatus::Existing, entry.first};
            }

            if (frozen)
                return {RegistrationStatus::Frozen};
            if (definitions.GetCount() >= capacity)
                return {RegistrationStatus::Full};

            const auto id = static_cast<MetricID>(definitions.GetCount()) + 1;
            if (!definitions.Add(id, definition))
                return {RegistrationStatus::Conflict};
            return {RegistrationStatus::Added, id};
        }

        void Freeze() { frozen = true; }
        bool IsFrozen() const { return frozen; }
        int GetCount() const { return definitions.GetCount(); }
        int GetCapacity() const { return capacity; }

        bool Resolve(const AnsiString &name, MetricID &out) const
        {
            for (const auto &entry : definitions)
            {
                if (entry.second.name == name)
                {
                    out = entry.first;
                    return true;
                }
            }
            return false;
        }

        // IDs are contiguous from 1, and valid only in this dictionary.
        bool Describe(MetricID id, MetricDefinition &out) const
        {
            return definitions.TryGetValueByKey(id, out);
        }
    };

    enum class SampleState : uint8
    {
        Pending, Complete, Partial, Unsupported, Dropped, Error, NotExecuted
    };

    enum class SampleReason : uint8
    {
        None, Capacity, Unavailable, UnsupportedSource, MissingSubmission,
        Cancelled, InvalidTiming, BackendError, Overflow, Conflict, Reset
    };

    struct SampleStatus
    {
        SampleState state = SampleState::Pending;
        SampleReason reason = SampleReason::None;
    };

    enum class SpanDomain : uint8 { CPU, GPU };

    struct SpanContext
    {
        FrameKey frame;
        uint64 span = 0;
        uint64 parent = 0;
        uint32 module_id = 0;
        uint32 stage_id = 0;
        uint64 correlation = 0;
        uint64 lane = 0;  ///< Thread or queue within the domain.
        uint64 view = 0;
        uint64 pass_instance = 0;
        uint64 element_type = 0;
        uint64 element_instance = 0;
        uint64 system = 0;
        SpanDomain domain = SpanDomain::CPU;
    };

    struct ProfileSpan
    {
        SpanContext context;
        MetricID metric = 0;
        uint64 begin_ns = 0;  ///< In the recording lane's clock domain.
        uint64 end_ns = 0;
        bool open = false;
        SampleStatus status;
    };

    struct ProfileValue
    {
        SpanContext context;
        MetricID metric = 0;
        uint64 value = 0;
        uint64 sequence = 0;  ///< Per-producer write sequence; ties between lanes break by lane.
        SampleStatus status;
    };

    struct ProfileBudget
    {
        uint32 max_cpu_spans_per_frame = 0;
        uint32 max_gpu_spans_per_frame = 0;
        uint32 max_values_per_frame = 0;
        uint32 max_pending_frames = 0;
        uint32 max_history_frames = 0;
    };
}
