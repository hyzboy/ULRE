#include <hgl/core/ProfileStream.h>
#include <hgl/log/Log.h>

using namespace hgl::profile;
using hgl::uint32;
using hgl::uint64;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileStream: %s", what);
        return ok;
    }

    ProfilePolicy MakePolicy()
    {
        ProfilePolicy policy;
        policy.level = ProfileLevel::Detailed;
        policy.budget.max_cpu_spans_per_frame = 4;
        policy.budget.max_values_per_frame = 4;
        policy.budget.max_pending_frames = 2;
        policy.budget.max_history_frames = 4;
        return policy;
    }

    class CaptureWriter : public ProfileStreamWriter
    {
    public:
        bool header_ok = false;
        uint32 version = 0;
        uint64 session = 0;
        int dictionary_count = 0;
        uint64 frames = 0;
        uint64 warmups = 0;
        uint64 last_serial = 0;

        bool WriteHeader(const ProfileStreamHeader &header) override
        {
            header_ok = header.version == 1 && header.dictionary_version == 7;
            version = header.version;
            session = header.session;
            return true;
        }
        bool WriteDictionary(const ProfileRegistry &registry) override
        {
            dictionary_count = 0;
            for (MetricID id = 1; id <= static_cast<MetricID>(registry.GetCount()); ++id)
            {
                MetricDefinition definition;
                if (registry.Describe(id, definition) && definition.IsValid())
                    ++dictionary_count;
            }
            return true;
        }
        bool WriteFrame(const FrameSnapshot &frame, bool warmup) override
        {
            ++frames;
            if (warmup)
                ++warmups;
            last_serial = frame.serial;
            return true;
        }
    };
}

int main()
{
    ProfileRegistry registry(4);
    (void)registry.Register({"Stream.Count", MetricKind::Counter, MetricUnit::Count, MetricAggregate::Sum});
    registry.Freeze();
    const ProfilePolicy policy = MakePolicy();
    const FrameSource source{7, 1, 2};
    ProfileFrameStore store;
    ProfileReadCursor cursor(store);
    ProfileStreamQueue queue(2);
    bool ok = true;
    for (uint64 frame = 1; frame <= 3; ++frame)
    {
        if (!store.Begin({1, frame}, source, policy) || !store.Seal({1, frame}))
            return Check(false, "stream frame stored");
        FrameSnapshot snapshot;
        if (!cursor.Poll(snapshot) || !queue.Push(snapshot, frame == 1))
            return Check(false, "stream cursor emits each stored frame");
    }
    ok &= Check(queue.Pushed() == 3 && queue.Dropped() == 1 && queue.Count() == 2,
                "bounded queue retains capacity and reports slow-consumer drops");
    CaptureWriter writer;
    ok &= Check(WriteProfileStreamHeader(writer, registry, 42, 7) && writer.header_ok &&
                writer.dictionary_count == 1 && writer.session == 42,
                "stream header carries version, session and dictionary contract");
    ok &= Check(queue.Drain(writer, 1) && writer.frames == 1 && writer.warmups == 1 &&
                queue.Count() == 1, "drain is bounded and preserves warmup marker");
    ok &= Check(queue.Drain(writer, 0) && writer.frames == 2 && writer.warmups == 1 &&
                writer.last_serial == 2 && queue.Count() == 0,
                "flush drains remaining snapshots in order");
    return ok ? 0 : 1;
}
