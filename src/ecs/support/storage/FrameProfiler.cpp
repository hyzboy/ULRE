#include<hgl/ecs/support/storage/FrameProfiler.h>
#include<hgl/core/ProfileSink.h>
#include<hgl/sync/Mutex.h>

namespace hgl::ecs
{
    namespace
    {
        hgl::Mutex & ProfileMutex()
        {
            static hgl::Mutex mutex;
            return mutex;
        }
    }//namespace
    namespace
    {
        /// perf 通道判定走**函数本地 static**：全局 static 化会在别的 TU 的静态初始化期
        /// 读到尚未构造的通道掩码（静态初始化顺序无保证）。
        bool ChannelDefault()
        {
            static const bool s_from_channel = ULRE_DEBUG_ON(Perf);
            return s_from_channel;
        }

        bool & ForceState()
        {
            static bool s_forced = false;
            return s_forced;
        }

        bool & ForceValue()
        {
            static bool s_value = false;
            return s_value;
        }

        uint64_t * UsTable()
        {
            static uint64_t s_us[kFrameProfileSlotCount] = {};
            return s_us;
        }

        uint64_t * CountTable()
        {
            static uint64_t s_count[kFrameProfileCountCount] = {};
            return s_count;
        }

        uint64_t & Samples()
        {
            static uint64_t s_samples = 0;
            return s_samples;
        }

        uint64_t & Dropped()
        {
            static uint64_t s_dropped = 0;
            return s_dropped;
        }

        const char * const kSlotNames[kFrameProfileSlotCount] =
        {
            "ScenePrePass",
            "AcquireSwapchain",
            "PreBeginFrame",
            "RenderCoreBegin",
            "TransformSubmit",
            "CameraPublish",
            "CollectPhase",
            "SyncWorldAddresses",
            "BatchPhase",
            "BufferCommit",
            "BufferUpload",
            "FrameSync",
            "BeginRenderPass",
            "DrawRecord",
            "EndFrame",
            "SubmitPresent",
            "CollectPreScan",
            "CollectMainLoop",
            "CollectPublish",
            "CollectCacheReplay",
            "BatchBuildMaterial",
            "BatchGPUCullGuard",
            "BatchFinalize",
            "AppTick",
            "SampleReadback",
        };

        const char * const kCountNames[kFrameProfileCountCount] =
        {
            "CollectPrimitives",
            "CollectItems",
            "Batches",
            "BucketGroups",
            "CollectCalls",
        };
    }//namespace

    const char * GetFrameProfileSlotName(FrameProfileSlot slot)
    {
        const uint32_t index = static_cast<uint32_t>(slot);

        return (index < kFrameProfileSlotCount) ? kSlotNames[index] : "?";
    }

    const char * GetFrameProfileCountName(FrameProfileCount slot)
    {
        const uint32_t index = static_cast<uint32_t>(slot);

        return (index < kFrameProfileCountCount) ? kCountNames[index] : "?";
    }

    void FrameProfiler::SetEnabled(bool on)
    {
        ForceState() = true;
        ForceValue() = on;
    }

    bool FrameProfiler::IsEnabled()
    {
        return ForceState() ? ForceValue() : ChannelDefault();
    }

    static uint64_t ProfileUsToNs(const uint64_t us)
    {
        return us > UINT64_MAX / 1000 ? UINT64_MAX : us * 1000;
    }

    void FrameProfiler::Add(FrameProfileSlot slot, uint64_t us)
    {
        if (!IsEnabled())
            return;

        const uint32_t index = static_cast<uint32_t>(slot);

        if (index < kFrameProfileSlotCount)
        {
            {
                hgl::MutexLock lock(&ProfileMutex());
                UsTable()[index] += us;
            }
            if (profile::ProfileThreadSink *sink = profile::GetProfileThreadSink())
                sink->OnSlotDuration(index, ProfileUsToNs(us));
        }
    }

    void FrameProfiler::Count(FrameProfileCount slot, uint64_t n)
    {
        if (!IsEnabled())
            return;

        const uint32_t index = static_cast<uint32_t>(slot);

        if (index < kFrameProfileCountCount)
        {
            {
                hgl::MutexLock lock(&ProfileMutex());
                CountTable()[index] += n;
            }
            if (profile::ProfileThreadSink *sink = profile::GetProfileThreadSink())
                sink->OnSlotCount(index, n);
        }
    }

    uint64_t FrameProfiler::GetUs(FrameProfileSlot slot)
    {
        const uint32_t index = static_cast<uint32_t>(slot);
        if (index >= kFrameProfileSlotCount)
            return 0;

        hgl::MutexLock lock(&ProfileMutex());
        return UsTable()[index];
    }

    uint64_t FrameProfiler::GetCount(FrameProfileCount slot)
    {
        const uint32_t index = static_cast<uint32_t>(slot);
        if (index >= kFrameProfileCountCount)
            return 0;

        hgl::MutexLock lock(&ProfileMutex());
        return CountTable()[index];
    }

    void FrameProfiler::Reset()
    {
        {
            hgl::MutexLock lock(&ProfileMutex());

            uint64_t *us = UsTable();
            uint64_t *count = CountTable();

            for (uint32_t i = 0; i < kFrameProfileSlotCount; ++i)
                us[i] = 0;

            for (uint32_t i = 0; i < kFrameProfileCountCount; ++i)
                count[i] = 0;

            Samples() = 0;
            Dropped() = 0;
        }

        SystemProfiler::Reset();
    }

    uint64_t FrameProfiler::SumUs()
    {
        hgl::MutexLock lock(&ProfileMutex());
        const uint64_t *us = UsTable();

        // 只累加**互不重叠的顶层槽**：`ScenePrePass..SubmitPresent` 连续 16 项，
        // 加 `AppTick` 与 `SampleReadback`。收集/合批的**子槽**是顶层槽的拆分，
        // 参与相加会把同一段时间算两遍 ⇒ 显式排除。
        uint64_t sum = 0;

        for (uint32_t i = static_cast<uint32_t>(FrameProfileSlot::ScenePrePass);
                        i <= static_cast<uint32_t>(FrameProfileSlot::SubmitPresent); ++i)
            sum += us[i];

        sum += us[static_cast<uint32_t>(FrameProfileSlot::AppTick)];
        sum += us[static_cast<uint32_t>(FrameProfileSlot::SampleReadback)];

        return sum;
    }

    uint64_t FrameProfiler::SampleCount()
    {
        hgl::MutexLock lock(&ProfileMutex());
        return Samples();
    }

    void FrameProfiler::CountSample()
    {
        if (IsEnabled())
        {
            hgl::MutexLock lock(&ProfileMutex());
            ++Samples();
        }
    }

    void FrameProfiler::DropSample()
    {
        if (IsEnabled())
        {
            hgl::MutexLock lock(&ProfileMutex());
            ++Dropped();
        }
    }

    uint64_t FrameProfiler::DroppedSamples()
    {
        hgl::MutexLock lock(&ProfileMutex());
        return Dropped();
    }

    bool FrameProfiler::GetSnapshot(Snapshot &out)
    {
        out = Snapshot();

        hgl::MutexLock lock(&ProfileMutex());

        const uint64_t *us = UsTable();
        const uint64_t *count = CountTable();

        for (uint32_t i = 0; i < kFrameProfileSlotCount; ++i)
            out.us[i] = us[i];

        for (uint32_t i = 0; i < kFrameProfileCountCount; ++i)
            out.count[i] = count[i];

        out.samples = Samples();
        out.dropped = Dropped();
        out.total_us = 0;

        for (uint32_t i = static_cast<uint32_t>(FrameProfileSlot::ScenePrePass);
                        i <= static_cast<uint32_t>(FrameProfileSlot::SubmitPresent); ++i)
            out.total_us += us[i];

        out.total_us += us[static_cast<uint32_t>(FrameProfileSlot::AppTick)];
        out.total_us += us[static_cast<uint32_t>(FrameProfileSlot::SampleReadback)];
        out.valid = true;
        return true;
    }

    // ── SystemProfiler ────────────────────────────────────────────────────────

    namespace
    {
        UnorderedMap<AnsiString, SystemProfileEntry> & SystemTable()
        {
            static UnorderedMap<AnsiString, SystemProfileEntry> s_table;
            return s_table;
        }
    }//anonymous

    void SystemProfiler::Add(const AnsiString & name, const AnsiString & module, uint32_t phase, uint64_t us)
    {
        if (!FrameProfiler::IsEnabled())
            return;

        UnorderedMap<AnsiString, SystemProfileEntry> & table = SystemTable();
        SystemProfileEntry * e = table.GetValuePointerByKey(name);

        if (!e)
        {
            SystemProfileEntry fresh;
            fresh.name  = name;
            fresh.module = module;
            fresh.phase = phase;
            table.Add(name, fresh);
            // 插入可能触发 rehash ⇒ 指针必须重新取
            e = table.GetValuePointerByKey(name);
            if (!e)
                return;
        }

        e->us += us;
        ++e->calls;

        if (e->module.IsEmpty())
            e->module = module;

        e->phase = phase;

        if (profile::ProfileThreadSink *sink = profile::GetProfileThreadSink())
            sink->OnSystem(name, module, phase, ProfileUsToNs(us));
    }

    void SystemProfiler::Snapshot(std::vector<SystemProfileEntry> & out)
    {
        out.clear();

        UnorderedMap<AnsiString, SystemProfileEntry> & table = SystemTable();

        for (auto & kv : table)
            out.push_back(kv.second);

        table.Clear();
    }

    void SystemProfiler::Reset()
    {
        SystemTable().Clear();
    }
}//namespace hgl::ecs
