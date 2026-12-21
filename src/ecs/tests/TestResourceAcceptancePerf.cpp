// TestResourceAcceptancePerf.cpp —— R7 性能证据（CPU 分位 / 锁竞争等待代理 /
// 分配峰值 / 逻辑清零量），输出固定字段 JSON 供证据文档引用。
//
// 说明与诚实边界：
//   · CPU 分位：每轮完整 Open→128/4096 项 AddUse→丢弃回收的耗时，输出
//     p50/p95/p99（微秒）。绝对值随机器漂移，只作量级与回归比较。
//   · 锁等待：生产 ResourceUseIndex 未暴露内部锁等待计时器，因此以「无竞争
//     查询单次耗时」与「多线程并发查询下同口径耗时」之差作为可观测等待代理，
//     同时记录竞争下 p95 绝对耗时；不把代理值伪称为内核锁等待时间。
//   · 分配峰值：进程 PrivateUsage 前后差 + 集合槽容量/活跃峰值。
//   · 逻辑清零量：丢弃回收时 `ResetUseStorageLocked` 对全部 Use 槽执行
//     `uses[i]=Use{}`，记录被清零槽数与其 `sizeof(ResourceUseSet::Use)` 字节数。
//   · 独立 GPU 计时由真机用例 TestResourceAcceptanceGpuR7 提供，不混入本台架。
//
// 纯 CPU：不创建 GPU 设备；使用 HGL 库与现有测试约定。

#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/time/Time.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/ValueArray.h>
#include <hgl/thread/Thread.h>

#include "TestThreadTeardown.h"

#include <stdlib.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#endif

using namespace hgl;
using namespace hgl::render;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using hgl::test::StopThreadOrExit;

namespace
{
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceAcceptancePerf 失败: %s", what);
        }
        return ok;
    }

    constexpr uint64 kTestIdentityDomain = 0x5237A2ull;

    ResourceIdentity MakeKey(const uint64 owner, const uint32 generation)
    {
        ResourceHandle<BufferTag>::SlotRef slot;
        slot.index      = static_cast<uint32>(owner);
        slot.generation = generation;

        const ResourceHandle<BufferTag> handle =
            ResourceHandle<BufferTag>::Make(kTestIdentityDomain, slot);

        return ResourceIdentity::Of(handle);
    }

    CommandOwner MakeOwner(const uint64 id, const uint32 generation)
    {
        CommandOwner o;
        o.id         = id;
        o.generation = generation;
        return o;
    }

    void SortSamples(ValueArray<double> &samples)
    {
        const int count = samples.GetCount();
        for (int i = 1; i < count; ++i)
        {
            const double key = samples[i];
            int j = i - 1;
            while (j >= 0 && samples[j] > key)
            {
                samples[j + 1] = samples[j];
                --j;
            }
            samples[j + 1] = key;
        }
    }

    double Percentile(const ValueArray<double> &sorted, const double p)
    {
        const int count = sorted.GetCount();
        if (count <= 0)
            return 0.0;

        int idx = int(p * double(count - 1) + 0.5);
        if (idx < 0) idx = 0;
        if (idx >= count) idx = count - 1;
        return sorted[idx];
    }

    struct ProcessMemory
    {
        size_t private_usage = 0;
        size_t peak_working_set = 0;
    };

    ProcessMemory ReadProcessMemory()
    {
        ProcessMemory out{};
#ifdef _WIN32
        PROCESS_MEMORY_COUNTERS_EX counters{};
        if (GetProcessMemoryInfo(GetCurrentProcess(),
                                 reinterpret_cast<PROCESS_MEMORY_COUNTERS *>(&counters),
                                 sizeof(counters)))
        {
            out.private_usage   = static_cast<size_t>(counters.PrivateUsage);
            out.peak_working_set = static_cast<size_t>(counters.PeakWorkingSetSize);
        }
#endif
        return out;
    }

    // ── CPU 分位：完整命令单元规模循环 ────────────────────────────────────
    void RunCpuScenario(const uint32 n, const int rounds, const uint64 owner_base)
    {
        ValueArray<double> samples;
        samples.Reserve(rounds);

        for (int r = 0; r < rounds; ++r)
        {
            const CommandOwner owner = MakeOwner(owner_base + static_cast<uint64>(r), 1);

            const uint64 t0 = GetMonotonicUs();

            ResourceUseSetOptions opt;
            opt.initial_reserve = 2u;
            opt.hard_budget     = 0u;

            ResourceUseSet set;
            bool ok = set.Open(owner, opt, true, "r7-perf-cpu") && set.BeginRecording().Ok();

            if (ok)
            {
                for (uint32 i = 0; i < n; ++i)
                {
                    ResourceLease lease;
                    if (!set.AddUse(MakeKey(100000ull + i, 1), ResourceUsage::Read, lease).Ok())
                    {
                        ok = false;
                        break;
                    }
                }
            }

            if (ok)
                ok = set.EndRecording().Ok() &&
                     set.RequestDiscard("r7-perf-cpu-cleanup").Ok() &&
                     set.ConfirmDiscard(owner, "r7-perf-cpu-cleanup").Ok();

            const double elapsed_us = double(GetMonotonicUs() - t0);

            if (!Check(ok, "CPU 分位场景每轮必须成功"))
                return;
            samples.Add(elapsed_us);
        }

        SortSamples(samples);
        const double p50 = Percentile(samples, 0.50);
        const double p95 = Percentile(samples, 0.95);
        const double p99 = Percentile(samples, 0.99);
        const double max = samples.GetCount() > 0 ? samples[samples.GetCount() - 1] : 0.0;

        GLogInfo(u8"[R7-PERF] cpu n=%u rounds=%d p50_us=%.2f p95_us=%.2f p99_us=%.2f max_us=%.2f",
                 n, rounds, p50, p95, p99, max);
        GLogInfo(u8"ulre.r7-cpu/1 {\"n\":%u,\"rounds\":%d,"
                 u8"\"p50_us\":%.2f,\"p95_us\":%.2f,\"p99_us\":%.2f,\"max_us\":%.2f}",
                 n, rounds, p50, p95, p99, max);
    }

    constexpr uint32 kRegistrationProbeBatch = 128u;
    constexpr int kRegistrationProbeRounds = 4;
    constexpr int kCapacityGetterMeasureCalls = 16384;

    void RunRegistrationProbeCycle(ResourceUseSet &set,
                                   ResourceUseIndex *index,
                                   const CommandOwner &owner,
                                   const uint32 initial_reserve,
                                   const uint32 use_count,
                                   const uint64 key_base,
                                   const char *scenario,
                                   const int cycle,
                                   const bool expect_reused_slots = false)
    {
        ResourceUseSetOptions opt;
        opt.initial_reserve = initial_reserve;
        opt.hard_budget = 0u;

        if (index)
            set.BindUseIndex(index);

        const uint64 open_start = GetMonotonicUs();
        bool ok = set.Open(owner, opt, true, "r7-registration-probe")
               && set.BeginRecording().Ok();
        const uint64 open_us = GetMonotonicUs() - open_start;
        if (!Check(ok, "registration probe Open/BeginRecording"))
            return;

        const uint32 batch_count = use_count / kRegistrationProbeBatch;
        ValueArray<double> batches;
        batches.Reserve(int(batch_count));
        uint32 capacity = set.GetUseStorageCapacity();
        uint32 capacity_growths = 0u;
        uint64 estimated_use_relocation_bytes = 0u;

        for (uint32 batch = 0u; batch < batch_count; ++batch)
        {
            const uint64 batch_start = GetMonotonicUs();
            for (uint32 item = 0u; item < kRegistrationProbeBatch; ++item)
            {
                const uint32 ordinal = batch * kRegistrationProbeBatch + item;
                ResourceLease lease;
                if (!set.AddUse(MakeKey(key_base + ordinal, 1),
                                ResourceUsage::Read, lease).Ok())
                {
                    ok = false;
                    break;
                }

                const uint32 next_capacity = set.GetUseStorageCapacity();
                if (next_capacity > capacity)
                {
                    ++capacity_growths;
                    estimated_use_relocation_bytes +=
                        uint64(capacity) * uint64(sizeof(ResourceUseSet::Use));
                    capacity = next_capacity;
                }
            }
            batches.Add(double(GetMonotonicUs() - batch_start));
            if (!ok)
                break;
        }

        Check(ok, "registration probe must register every identity");
        Check(set.GetActiveUseCount() == use_count,
              "registration probe active count");
        Check(capacity_growths <= 16u,
              "dynamic use storage growth must be amortized rather than per registration");
        if (expect_reused_slots || initial_reserve >= use_count)
            Check(capacity_growths == 0u,
                  "available use slots must be reused without growing storage");
        if (index)
            Check(index->GetStats().live_entries == use_count,
                  "registration probe index count");

        const uint64 getter_start = GetMonotonicUs();
        uint32 getter_sink = 0u;
        for (int i = 0; i < kCapacityGetterMeasureCalls; ++i)
            getter_sink += set.GetUseStorageCapacity();
        const double getter_ns_per_call =
            double(GetMonotonicUs() - getter_start) * 1000.0 / double(kCapacityGetterMeasureCalls);
        (void)getter_sink;

        SortSamples(batches);
        const double p50_us = Percentile(batches, 0.50);
        const double p95_us = Percentile(batches, 0.95);
        GLogInfo(u8"ulre.r7-registration/1 {\"scenario\":\"%s\",\"cycle\":%d,"
                 u8"\"uses\":%u,\"batch_uses\":%u,\"batch_count\":%d,"
                 u8"\"open_begin_us\":%llu,\"batch_p50_us\":%.2f,\"batch_p95_us\":%.2f,"
                 u8"\"use_capacity_growths\":%u,\"use_storage_capacity\":%u,"
                 u8"\"use_slots\":%u,\"estimated_use_relocation_bytes\":%llu,"
                 u8"\"capacity_getter_ns_per_call\":%.2f,"
                 u8"\"index_registered\":%s}",
                 scenario, cycle, use_count, kRegistrationProbeBatch,
                 batches.GetCount(),
                 static_cast<unsigned long long>(open_us), p50_us, p95_us,
                 capacity_growths, set.GetUseStorageCapacity(), set.GetUseSlotCount(),
                 static_cast<unsigned long long>(estimated_use_relocation_bytes),
                 getter_ns_per_call,
                 index ? "true" : "false");

        Check(set.EndRecording().Ok(), "registration probe EndRecording");
        Check(set.RequestDiscard("r7-registration-probe-cleanup").Ok(),
              "registration probe discard request");
        Check(set.ConfirmDiscard(owner, "r7-registration-probe-cleanup").Ok(),
              "registration probe discard confirmation");
        if (index)
            Check(index->GetStats().live_entries == 0u,
                  "registration probe index cleanup");
    }

    void RunRegistrationProbeScale(const uint32 use_count,
                                   const uint64 owner_base,
                                   const uint64 key_base)
    {
        for (int round = 0; round < kRegistrationProbeRounds; ++round)
        {
            {
                ResourceUseIndex index;
                ResourceUseSet set;
                RunRegistrationProbeCycle(set, &index,
                    MakeOwner(owner_base + uint64(round), 1u), 2u,
                    use_count, key_base,
                    "fresh-indexed-dynamic", round);
            }
            {
                ResourceUseSet set;
                RunRegistrationProbeCycle(set, nullptr,
                    MakeOwner(owner_base + 100ull + uint64(round), 1u), 2u,
                    use_count, key_base + 100000ull,
                    "fresh-unindexed-dynamic", round);
            }
            {
                ResourceUseIndex index;
                ResourceUseSet set;
                RunRegistrationProbeCycle(set, &index,
                    MakeOwner(owner_base + 200ull + uint64(round), 1u), use_count,
                    use_count, key_base + 200000ull,
                    "fresh-indexed-prereserved", round);
            }
        }

        ResourceUseIndex index;
        ResourceUseSet set;
        const CommandOwner owner = MakeOwner(owner_base + 300ull, 1u);
        for (int cycle = 0; cycle < kRegistrationProbeRounds; ++cycle)
            RunRegistrationProbeCycle(set, &index, owner, 2u, use_count, key_base + 300000ull,
                                     "same-set-indexed-reuse", cycle, cycle > 0);
    }

    void RunRegistrationProbe()
    {
        GLogInfo(u8"ulre.r7-registration-meta/1 {\"batch_timing_includes\":\"one GetUseStorageCapacity per AddUse\","
                 u8"\"capacity_getter_measure_calls\":%d}", kCapacityGetterMeasureCalls);
        RunRegistrationProbeScale(4096u, 720000ull, 400000ull);
        RunRegistrationProbeScale(16384u, 760000ull, 500000ull);
    }

    // ── 锁等待代理：无竞争 vs 多线程并发查询 ───────────────────────────────
    struct ContentionQueryWorker : public hgl::Thread
    {
        ResourceUseIndex *index = nullptr;
        const ResourceIdentity *keys = nullptr;
        uint32 count = 0;
        int local_queries = 0;

        bool Execute() override
        {
            UseIndexReport report;
            const ResourceIdentity &key = keys[static_cast<uint32>(local_queries) % count];
            (void)index->Query(key, report);
            ++local_queries;
            return !IsStopRequested();
        }
    };

    void MeasureQueryBatch(ResourceUseIndex &index,
                           const ResourceIdentity *keys,
                           const uint32 key_count,
                           const int batches,
                           ValueArray<double> &out_us)
    {
        for (int b = 0; b < batches; ++b)
        {
            const uint64 t0 = GetMonotonicUs();
            for (int k = 0; k < 100; ++k)
            {
                UseIndexReport report;
                (void)index.Query(keys[static_cast<uint32>((b * 100 + k) % int(key_count))],
                                  report);
            }
            out_us.Add(double(GetMonotonicUs() - t0) / 100.0);
        }
    }

    void RunLockContentionScenario()
    {
        constexpr uint32 kKeys = 1024u;
        constexpr int kBatches = 64;
        constexpr int kWorkers = 3;

        ResourceUseIndex index;
        ResourceUseSet set;
        CommandOwner owner = MakeOwner(880000ull, 1);
        ResourceUseSetOptions opt;
        opt.initial_reserve = 2u;
        opt.hard_budget     = 0u;
        set.BindUseIndex(&index);
        if (!Check(set.Open(owner, opt, true, "r7-perf-lock"), "锁场景 Open") ||
            !Check(set.BeginRecording().Ok(), "锁场景 BeginRecording"))
            return;

        ValueArray<ResourceIdentity> keys;
        keys.Reserve(static_cast<int>(kKeys));
        for (uint32 i = 0; i < kKeys; ++i)
            keys.Add(MakeKey(200000ull + i, 1));

        for (uint32 i = 0; i < kKeys; ++i)
        {
            ResourceLease lease;
            if (!Check(set.AddUse(keys[static_cast<int>(i)], ResourceUsage::Read, lease).Ok(),
                       "锁场景用途登记"))
                return;
        }

        ValueArray<double> uncontended;
        uncontended.Reserve(kBatches);
        MeasureQueryBatch(index, keys.GetData(), kKeys, kBatches, uncontended);
        SortSamples(uncontended);

        ContentionQueryWorker workers[kWorkers];
        for (int w = 0; w < kWorkers; ++w)
        {
            workers[w].index = &index;
            workers[w].keys  = keys.GetData();
            workers[w].count = kKeys;
            Check(workers[w].Start(), "锁场景竞争线程必须启动");
        }

        ValueArray<double> contended;
        contended.Reserve(kBatches);
        MeasureQueryBatch(index, keys.GetData(), kKeys, kBatches, contended);

        int total_worker_queries = 0;
        for (int w = 0; w < kWorkers; ++w)
        {
            StopThreadOrExit(workers[w], "锁场景竞争线程必须在限时内结束");
            total_worker_queries += workers[w].local_queries;
            Check(workers[w].local_queries > 0, "锁场景竞争线程必须实际查询");
        }

        SortSamples(contended);
        const double uncontended_p50 = Percentile(uncontended, 0.50);
        const double uncontended_p95 = Percentile(uncontended, 0.95);
        const double contended_p50   = Percentile(contended, 0.50);
        const double contended_p95   = Percentile(contended, 0.95);
        double wait_delta = contended_p50 - uncontended_p50;
        if (wait_delta < 0.0)
            wait_delta = 0.0;

        GLogInfo(u8"[R7-PERF] lock uncontended_p50_us=%.3f uncontended_p95_us=%.3f "
                 u8"contended_p50_us=%.3f contended_p95_us=%.3f wait_delta_p50_us=%.3f "
                 u8"worker_queries=%d",
                 uncontended_p50, uncontended_p95,
                 contended_p50, contended_p95, wait_delta, total_worker_queries);
        GLogInfo(u8"ulre.r7-lock/1 {\"keys\":%u,\"batches\":%d,\"workers\":%d,"
                 u8"\"uncontended_p50_us\":%.3f,\"uncontended_p95_us\":%.3f,"
                 u8"\"contended_p50_us\":%.3f,\"contended_p95_us\":%.3f,"
                 u8"\"wait_delta_p50_us\":%.3f,\"worker_queries\":%d,"
                 u8"\"note\":\"contended op latency delta proxy; production lock wait counter not exposed\"}",
                 kKeys, kBatches, kWorkers,
                 uncontended_p50, uncontended_p95,
                 contended_p50, contended_p95, wait_delta, total_worker_queries);

        Check(set.RequestDiscard("r7-perf-lock-cleanup").Ok(), "锁场景丢弃请求");
        Check(set.ConfirmDiscard(owner, "r7-perf-lock-cleanup").Ok(), "锁场景确认丢弃");
        Check(index.GetStats().live_entries == 0u, "锁场景清理后索引清零");
    }

    // ── 分配峰值 + 逻辑清零量（16384 规模）────────────────────────────────
    void RunAllocationAndZeroScenario()
    {
        constexpr uint32 kCount = 16384u;

        ResourceUseIndex index;
        ResourceUseSetOptions opt;
        opt.initial_reserve = 2u;
        opt.hard_budget     = 0u;

        ResourceUseSet set;
        set.BindUseIndex(&index);

        const CommandOwner owner = MakeOwner(990000ull, 1);

        const ProcessMemory mem_before = ReadProcessMemory();

        if (!Check(set.Open(owner, opt, true, "r7-perf-alloc"), "分配场景 Open") ||
            !Check(set.BeginRecording().Ok(), "分配场景 BeginRecording"))
            return;

        bool added = true;
        for (uint32 i = 0; i < kCount; ++i)
        {
            ResourceLease lease;
            if (!set.AddUse(MakeKey(300000ull + i, 1), ResourceUsage::Read, lease).Ok())
            {
                added = false;
                break;
            }
        }

        Check(added, "分配场景 16384 项必须全部登记成功");

        const ProcessMemory mem_after = ReadProcessMemory();
        const uint32 storage_capacity = set.GetUseStorageCapacity();
        const uint32 slot_count       = set.GetUseSlotCount();
        const uint32 active_count     = set.GetActiveUseCount();

        ResourceUseSetReport report;
        set.GetReport(report);

        // 丢弃回收会对全部 Use 槽执行逻辑清零。
        const uint32 zero_slots = slot_count;
        const uint64 zero_bytes = uint64(zero_slots) * uint64(sizeof(ResourceUseSet::Use));

        Check(set.EndRecording().Ok(), "分配场景 EndRecording");
        Check(set.RequestDiscard("r7-perf-alloc-cleanup").Ok(), "分配场景丢弃请求");
        Check(set.ConfirmDiscard(owner, "r7-perf-alloc-cleanup").Ok(), "分配场景确认丢弃");

        const uint32 active_after = set.GetActiveUseCount();
        Check(active_after == 0u, "丢弃回收后活跃用途必须归零");
        Check(index.GetStats().live_entries == 0u, "丢弃回收后索引条目必须归零");

        const size_t private_delta = mem_after.private_usage >= mem_before.private_usage
            ? mem_after.private_usage - mem_before.private_usage
            : 0u;

        GLogInfo(u8"[R7-PERF] alloc n=%u active=%u capacity=%u slots=%u peak=%u "
                 u8"private_before=%zu private_after=%zu private_delta=%zu peak_ws=%zu "
                 u8"logical_zero_slots=%u logical_zero_bytes=%llu use_size=%zu",
                 kCount, active_count, storage_capacity, slot_count, report.peak_active,
                 mem_before.private_usage, mem_after.private_usage, private_delta,
                 mem_after.peak_working_set,
                 zero_slots, static_cast<unsigned long long>(zero_bytes),
                 sizeof(ResourceUseSet::Use));
        GLogInfo(u8"ulre.r7-alloc/1 {\"n\":%u,\"active_peak\":%u,\"storage_capacity\":%u,"
                 u8"\"slot_count\":%u,\"report_peak_active\":%u,"
                 u8"\"private_before_bytes\":%zu,\"private_after_bytes\":%zu,"
                 u8"\"private_delta_bytes\":%zu,\"peak_working_set_bytes\":%zu,"
                 u8"\"logical_zero_slots\":%u,\"logical_zero_bytes\":%llu,\"use_size_bytes\":%zu}",
                 kCount, active_count, storage_capacity, slot_count, report.peak_active,
                 mem_before.private_usage, mem_after.private_usage, private_delta,
                 mem_after.peak_working_set,
                 zero_slots, static_cast<unsigned long long>(zero_bytes),
                 sizeof(ResourceUseSet::Use));
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceAcceptancePerf"));

    GLogInfo(u8"ulre.r7-perf-meta/1 {\"logical_storage_reset\":\"ResetUseStorageLocked zeros every Use slot via uses[i]=Use{}\",\"lock_wait_note\":\"proxy=contended-query-p50 minus uncontended-query-p50\"}");

    RunCpuScenario(128u, 128, 700000ull);
    RunCpuScenario(4096u, 64, 710000ull);
    RunRegistrationProbe();
    RunLockContentionScenario();
    RunAllocationAndZeroScenario();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceAcceptancePerf: %d 项失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceAcceptancePerf: 全部通过 ===");
    return 0;
}
