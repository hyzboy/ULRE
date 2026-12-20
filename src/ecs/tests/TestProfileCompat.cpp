#include <hgl/core/ProfileSink.h>
#include <hgl/ecs/support/storage/FrameProfiler.h>
#include <hgl/log/Log.h>

using namespace hgl;
using namespace hgl::ecs;
using namespace hgl::profile;

namespace
{
    bool Check(bool ok, const char *what)
    {
        if (!ok)
            GLogError(u8"TestProfileCompat: %s", what);
        return ok;
    }

    class SinkRecorder : public ProfileThreadSink
    {
    public:
        uint64 durations_ns = 0;
        uint64 duration_calls = 0;
        uint32 last_slot = 0;
        uint64 counts = 0;
        uint64 systems_ns = 0;
        uint32 system_calls = 0;

        void OnSlotDuration(uint32_t slot, uint64_t ns) override
        {
            last_slot = slot;
            durations_ns += ns;
            ++duration_calls;
        }
        void OnSlotCount(uint32_t slot, uint64_t count) override
        {
            last_slot = slot;
            counts += count;
        }
        void OnSystem(const AnsiString &, const AnsiString &, uint32_t, uint64_t ns) override
        {
            systems_ns += ns;
            ++system_calls;
        }
    };

    bool TestLegacyWindowAndSink()
    {
        FrameProfiler::SetEnabled(true);
        FrameProfiler::Reset();
        SinkRecorder sink;
        ScopedProfileThreadSink scoped(&sink);
        FrameProfiler::Add(FrameProfileSlot::CollectPhase, 12);
        FrameProfiler::Add(FrameProfileSlot::CollectMainLoop, 3);
        FrameProfiler::Count(FrameProfileCount::CollectItems, 4);
        FrameProfiler::CountSample();
        SystemProfiler::Add("TestSystem", "TestModule", 2, 7);
        FrameProfiler::Snapshot snap;
        bool ok = Check(FrameProfiler::GetSnapshot(snap) && snap.valid &&
                        snap.us[static_cast<uint32_t>(FrameProfileSlot::CollectPhase)] == 12 &&
                        snap.us[static_cast<uint32_t>(FrameProfileSlot::CollectMainLoop)] == 3 &&
                        snap.count[static_cast<uint32_t>(FrameProfileCount::CollectItems)] == 4 &&
                        snap.samples == 1 && snap.total_us == 12,
                        "old window values and non-overlapping SumUs are preserved");
        ok &= Check(sink.duration_calls == 2 && sink.durations_ns == 15000 && sink.counts == 4 &&
                    sink.system_calls == 1 && sink.systems_ns == 7000 &&
                    sink.last_slot == static_cast<uint32_t>(FrameProfileCount::CollectItems),
                    "write boundaries deliver one sink event per old write");
        // The old reader does not consume data, and Reset must not erase the sink's stream.
        ok &= Check(FrameProfiler::GetSnapshot(snap) && snap.samples == 1,
                    "repeated old snapshot reads are non-destructive");
        FrameProfiler::Reset();
        ok &= Check(FrameProfiler::SumUs() == 0 && FrameProfiler::SampleCount() == 0 &&
                    sink.duration_calls == 2 && sink.systems_ns == 7000,
                    "old Reset clears only the legacy window");
        FrameProfiler::Add(FrameProfileSlot::AppTick, 2);
        ok &= Check(sink.duration_calls == 3 && sink.last_slot == static_cast<uint32_t>(FrameProfileSlot::AppTick),
                    "legacy writes after reset still reach the independent consumer");
        FrameProfiler::SetEnabled(false);
        FrameProfiler::Reset();
        FrameProfiler::Add(FrameProfileSlot::AppTick, 9);
        ok &= Check(sink.duration_calls == 3 && FrameProfiler::SumUs() == 0,
                    "disabled old profiler does not time or notify");
        return ok;
    }
}

int main()
{
    return TestLegacyWindowAndSink() ? 0 : 1;
}
