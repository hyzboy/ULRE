// TestResourceAcceptanceR7.cpp —— R7 全链路验收（规模 / 原子性 / 退休反例）
//
// 纯 CPU（真实生产 ResourceUseSet / ResourceUseIndex / BufferManager /
// BufferLifecycleBook / BufferRetireRing），不创建 GPU 设备。
//
// 覆盖计划 R7 的四类 CPU 判据：
//   S1 单命令单元 128 / 129 / 4096 / 16384 用途规模与索引登记/回收；
//   S2 3 个命令单元 × 400 用途共享同一索引；
//   S3 33 个集合同一资源身份，闭入后拒绝新用途；
//   S4 跨 1024 并发查询下的同身份覆盖 / 闭入 / 换代号际；
//   A1 4096 规模分配失败回滚与重试；闭入竞态整体回滚、共享索引不污染；
//   R1 CB1/CB2 持有 A → 关闭 → 提交/丢弃 → 可重提交完成仍不退休 →
//      Reset 后恰好退休一次；同槽新代际不受影响。

#include <hgl/scene/mesh/Primitive.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/ResourceVersionAuthority.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/scene/core/BufferLifecycleBook.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/thread/Thread.h>
#include <hgl/type/ValueArray.h>
#include <hgl/time/Time.h>

#include "TestThreadTeardown.h"
#include <cstring>

using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl;
using hgl::scene::BufferLifecycleBook;
using hgl::scene::BufferLifecycleStats;
using hgl::scene::BufferManager;
using hgl::scene::BufferManagerTestAccess;
using hgl::scene::BufferReleaseStatus;
using hgl::scene::BufferRetireRing;
using hgl::test::StopThreadOrExit;
using hgl::test::WaitThreadOrExit;

namespace hgl::scene
{
    struct BufferManagerTestAccess
    {
        static BufferManager *Create(GraphicsContext *gc) { return new BufferManager(gc); }
        static void Destroy(BufferManager *manager) { delete manager; }

        static BufferHandle RegisterManaged(BufferManager *manager, BufferOwner *payload)
        {
            return manager->CommitManagedRegistration(payload);
        }
    };
}

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceAcceptanceR7 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    constexpr uint64 kTestIdentityDomain = 0x5237A1ull;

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

    GpuSubmissionToken MakeToken(const uint64 queue_instance, const uint64 serial)
    {
        GpuSubmissionToken token;
        token.queue_instance    = queue_instance;
        token.device_generation = 1;
        token.submit_serial     = serial;
        token.submitted         = 1;
        return token;
    }

    /// 一个命令单元在当前集合中登记 n 项用途，返回是否全部成功。
    bool AddMany(ResourceUseSet &set, const uint64 key_base, const uint32 n)
    {
        for (uint32 i = 0; i < n; ++i)
        {
            ResourceLease lease;
            if (!set.AddUse(MakeKey(key_base + i, 1), ResourceUsage::Read, lease).Ok())
                return false;
        }
        return true;
    }

    // ── S1：单 CB 128 / 129 / 4096 / 16384 ────────────────────────────────
    void TestSingleCommandBufferScale()
    {
        const uint32 sizes[] = { 128u, 129u, 4096u, 16384u };
        uint64 base = 10000ull;

        for (const uint32 n : sizes)
        {
            ResourceUseIndex index;
            ResourceUseSetOptions opt;
            opt.initial_reserve = 2u;
            opt.hard_budget     = 0u;

            ResourceUseSet set;
            set.BindUseIndex(&index);

            if (!Check(set.Open(MakeOwner(1000ull + n, 1), opt, true, "r7-single-cb"),
                       "S1 Open 必须成功"))
                continue;
            if (!Check(set.BeginRecording().Ok(), "S1 BeginRecording 必须成功"))
                continue;

            const uint64 t0 = GetMonotonicUs();
            const bool added = AddMany(set, base, n);
            const uint64 spent_us = GetMonotonicUs() - t0;

            Check(added, "S1 全部用途登记必须成功");
            Check(set.GetActiveUseCount() == n, "S1 活跃用途数必须精确等于规模");
            Check(set.GetUseSlotCount() >= n, "S1 槽数必须随规模增长");
            Check(index.GetStats().live_entries == n, "S1 索引登记数必须精确等于规模");
            Check(index.GetStats().registered == static_cast<uint64>(n),
                  "S1 索引发布必须恰好 N 次（O(N)）");

            ResourceUseSetReport report;
            set.GetReport(report);
            Check(report.peak_active == n, "S1 峰值活跃必须达到规模");

            ResourceUsage u = ResourceUsage::Write;
            uint32 cl = 0;
            Check(set.QueryUse(MakeKey(base, 1), u, cl) && cl == 1u,
                  "S1 首项用途可查");
            Check(set.QueryUse(MakeKey(base + n - 1u, 1), u, cl) && cl == 1u,
                  "S1 末项用途可查（不得被旧常量截断）");

            Check(set.EndRecording().Ok(), "S1 EndRecording 必须成功");
            Check(set.RequestDiscard("r7-single-cleanup").Ok(), "S1 丢弃请求");
            Check(set.ConfirmDiscard(MakeOwner(1000ull + n, 1), "r7-single-cleanup").Ok(),
                  "S1 所有者确认丢弃");
            Check(set.GetActiveUseCount() == 0u, "S1 丢弃后用途清零");
            Check(index.GetStats().live_entries == 0u, "S1 丢弃后索引条目清零");

            GLogInfo(u8"[R7-SCALE] single_cb n=%u add_us=%llu slots=%u peak=%u",
                     n,
                     static_cast<unsigned long long>(spent_us),
                     set.GetUseSlotCount(), report.peak_active);

            base += 20000ull;
        }
    }

    // ── S2：3 CB × 400 ───────────────────────────────────────────────────
    void TestThreeCommandBuffers400()
    {
        constexpr uint32 kSets = 3u;
        constexpr uint32 kPerSet = 400u;

        ResourceUseIndex index;
        ResourceUseSet sets[kSets];
        CommandOwner owners[kSets];
        ResourceUseSetOptions opt;
        opt.initial_reserve = 2u;
        opt.hard_budget     = 0u;
        bool all_ok = true;

        for (uint32 s = 0; s < kSets; ++s)
        {
            owners[s] = MakeOwner(2000ull + s, 1);
            sets[s].BindUseIndex(&index);

            all_ok = Check(sets[s].Open(owners[s], opt, true, "r7-3cb400"), "S2 Open") && all_ok;
            all_ok = Check(sets[s].BeginRecording().Ok(), "S2 BeginRecording") && all_ok;

            for (uint32 i = 0; i < kPerSet; ++i)
            {
                ResourceLease lease;
                all_ok = Check(sets[s].AddUse(MakeKey(50000ull + s * kPerSet + i, 1),
                                              ResourceUsage::Read, lease).Ok(),
                               "S2 AddUse") && all_ok;
            }

            all_ok = Check(sets[s].GetActiveUseCount() == kPerSet, "S2 每 CB 400 活跃") && all_ok;
        }

        Check(all_ok, "S2 三个命令单元全部登记成功");
        Check(index.GetStats().live_entries == kSets * kPerSet,
              "S2 索引条目必须为 3×400=1200");
        Check(index.GetStats().registered == static_cast<uint64>(kSets * kPerSet),
              "S2 索引发布次数必须为 1200");

        for (uint32 s = 0; s < kSets; ++s)
        {
            Check(sets[s].EndRecording().Ok(), "S2 EndRecording");
            Check(sets[s].RequestDiscard("r7-3cb400-cleanup").Ok(), "S2 丢弃请求");
            Check(sets[s].ConfirmDiscard(owners[s], "r7-3cb400-cleanup").Ok(),
                  "S2 所有者确认丢弃");
        }

        Check(index.GetStats().live_entries == 0u, "S2 全部丢弃后索引清零");
        GLogInfo(u8"[R7-SCALE] three_cb_400 total_uses=%u", kSets * kPerSet);
    }

    // ── S3：33 集合同资源 ────────────────────────────────────────────────
    void TestThirtyThreeSetsSameResource()
    {
        constexpr uint32 kSets = 33u;
        const ResourceIdentity shared = MakeKey(70000ull, 1);

        ResourceUseIndex index;
        ResourceUseSet sets[kSets];
        CommandOwner owners[kSets];
        bool all_ok = true;

        for (uint32 s = 0; s < kSets; ++s)
        {
            owners[s] = MakeOwner(3000ull + s, 1);
            sets[s].BindUseIndex(&index);

            all_ok = Check(sets[s].Open(owners[s], 8u, true, "r7-33same"), "S3 Open") && all_ok;
            all_ok = Check(sets[s].BeginRecording().Ok(), "S3 BeginRecording") && all_ok;

            ResourceLease lease;
            all_ok = Check(sets[s].AddUse(shared, ResourceUsage::Read, lease).Ok(),
                           "S3 同身份用途登记") && all_ok;
        }

        Check(all_ok, "S3 33 个集合必须全部成功持有同一资源");
        Check(index.GetStats().live_entries == kSets,
              "S3 索引必须记录 33 个集合的持有");

        UseIndexReport report;
        Check(index.Query(shared, report) == UseIndexVerdict::Pending,
              "S3 33 个持有者时结论必须为 Pending");
        Check(report.indexed_sets == kSets && report.recording == kSets,
              "S3 报告必须计入全部 33 个录制中持有者");

        Check(index.CloseIdentity(shared), "S3 闭入同一身份必须成功");
        Check(index.IsIdentityClosed(shared), "S3 闭入状态可查");

        // 闭入后新集合不得再加入该身份，且失败不得留下状态。
        {
            ResourceUseSet late;
            CommandOwner late_owner = MakeOwner(3999ull, 1);
            Check(late.Open(late_owner, 8u, true, "r7-33late"), "S3 后到集合 Open");
            late.BindUseIndex(&index);
            Check(late.BeginRecording().Ok(), "S3 后到集合录制");
            ResourceLease lease;
            const FrameDiag diag = late.AddUse(shared, ResourceUsage::Read, lease);
            Check(diag.status == FrameSubmitStatus::Rejected &&
                  diag.reason && strcmp(diag.reason, "identity-closing-no-new-use") == 0,
                  "S3 闭入后新用途必须被拒绝");
            Check(late.GetActiveUseCount() == 0u, "S3 闭入拒绝不得留下本地用途");
            Check(index.GetStats().live_entries == kSets, "S3 闭入拒绝不得改变索引");
            late.RequestDiscard("r7-33late-cleanup");
            late.ConfirmDiscard(late_owner, "r7-33late-cleanup");
        }

        for (uint32 s = 0; s < kSets; ++s)
        {
            Check(sets[s].RequestDiscard("r7-33-cleanup").Ok(), "S3 丢弃请求");
            Check(sets[s].ConfirmDiscard(owners[s], "r7-33-cleanup").Ok(),
                  "S3 所有者确认丢弃");
        }

        Check(index.GetStats().live_entries == 0u, "S3 全部丢弃后索引条目清零");
        index.Forget(shared);
        Check(index.ClosedCount() == 0u, "S3 Forget 后闭入记录清零");
        GLogInfo(u8"[R7-SCALE] same_resource_sets=%u", kSets);
    }

    // ── S4：跨 1024 并发查询下的覆盖 / 关闭 / 换代 ───────────────────────
    struct R7QueryWorker : public hgl::Thread
    {
        ResourceUseIndex *index = nullptr;
        const ResourceIdentity *keys = nullptr;
        uint32 count = 0;
        hgl::atom_bool running{false};
        hgl::atom_int  started{0};

        int queries = 0;
        int unknown = 0;

        bool Execute() override
        {
            if (started.load() == 0)
                started.store(1);

            UseIndexReport report;
            const ResourceIdentity &key = keys[static_cast<uint32>(queries) % count];
            const UseIndexVerdict verdict = index->Query(key, report);

            ++queries;
            if (verdict == UseIndexVerdict::Unknown)
                ++unknown;

            hgl::SleepSecond(0.00001);
            return !IsStopRequested();
        }
    };

    void TestCross1024ConcurrentOverwriteCloseGeneration()
    {
        constexpr uint32 kCount = 1024u;

        ResourceUseIndex index;
        ResourceUseSet set;
        CommandOwner owner = MakeOwner(4000ull, 1);
        ResourceUseSetOptions opt;
        opt.initial_reserve = 2u;
        opt.hard_budget     = 0u;

        set.BindUseIndex(&index);
        Check(set.Open(owner, opt, true, "r7-cross1024"), "S4 Open");
        Check(set.BeginRecording().Ok(), "S4 BeginRecording");

        hgl::ValueArray<ResourceIdentity> keys;
        keys.Reserve(static_cast<int>(kCount));
        for (uint32 i = 0; i < kCount; ++i)
            keys.Add(MakeKey(80000ull + i, 1));

        ResourceLease leases[kCount];
        bool base_ok = true;
        for (uint32 i = 0; i < kCount; ++i)
            base_ok = Check(set.AddUse(keys[static_cast<int>(i)], ResourceUsage::Read,
                                       leases[i]).Ok(), "S4 初始用途登记") && base_ok;

        Check(base_ok, "S4 1024 项初始用途全部登记");
        Check(set.GetActiveUseCount() == kCount, "S4 初始活跃数 1024");
        Check(index.GetStats().live_entries == kCount, "S4 初始索引条目 1024");

        R7QueryWorker workers[2];
        bool workers_ok = true;
        for (int w = 0; w < 2; ++w)
        {
            workers[w].index = &index;
            workers[w].keys  = keys.GetData();
            workers[w].count = kCount;
            workers_ok = Check(workers[w].Start(), "S4 查询线程必须启动") && workers_ok;
        }

        // 等待并发查询线程真正进入循环，避免主线程先跑完导致“并发”名不副实。
        const double ready_deadline = GetMonotonicSec() + 5.0;
        while ((workers[0].started.load() == 0 || workers[1].started.load() == 0) &&
               GetMonotonicSec() < ready_deadline)
            hgl::SleepSecond(0.001);
        Check(workers[0].started.load() != 0 && workers[1].started.load() != 0,
              "S4 查询线程必须实际进入查询循环");

        bool cycle_ok = true;
        uint32 generation_changes = 0;

        for (uint32 i = 0; i < kCount; ++i)
        {
            const ResourceIdentity &key = keys[static_cast<int>(i)];
            ResourceLease &old = leases[i];
            const ResourceLease stale = old;

            // 覆盖：释放旧持有后重新登记同一身份（换代）。
            if (!set.ReleaseUse(old).Ok())
                cycle_ok = false;

            ResourceLease fresh;
            if (!set.AddUse(key, ResourceUsage::Write, fresh).Ok())
                cycle_ok = false;
            else if (fresh.slot != stale.slot || fresh.epoch == stale.epoch)
                cycle_ok = false;
            else
            {
                old = fresh;
                ++generation_changes;
            }

            if (set.ReleaseUse(stale).status != FrameSubmitStatus::Invalid)
                cycle_ok = false;

            // 关闭：释放该身份后闭入再撤销（未产生用途的关闭可撤销）。
            if (!set.ReleaseUse(old).Ok())
                cycle_ok = false;
            if (!index.CloseIdentity(key))
                cycle_ok = false;
            if (!index.IsIdentityClosed(key))
                cycle_ok = false;
            if (!index.ReopenIdentity(key))
                cycle_ok = false;
            if (index.IsIdentityClosed(key))
                cycle_ok = false;

            // 换代：重新登记同一身份，旧代际租约保持失效。
            ResourceLease regen;
            if (!set.AddUse(key, ResourceUsage::Read, regen).Ok())
                cycle_ok = false;
            else if (regen.slot != stale.slot || regen.epoch <= stale.epoch)
                cycle_ok = false;
            else
            {
                old = regen;
                ++generation_changes;
            }

            if ((i & 63u) == 0u)
                hgl::SleepSecond(0.0001);
        }

        for (int w = 0; w < 2; ++w)
            StopThreadOrExit(workers[w], "S4 查询线程必须在限时内结束");

        int total_queries = 0;
        int total_unknown = 0;
        for (int w = 0; w < 2; ++w)
        {
            total_queries += workers[w].queries;
            total_unknown += workers[w].unknown;
            Check(workers[w].queries > 0, "S4 查询线程必须实际执行过查询");
            Check(workers[w].unknown == 0, "S4 并发查询不得返回 Unknown");
        }

        // 闭入后新用途拒绝：使用从未占用的新身份，避免毒化主集合。
        uint32 close_rejects = 0;
        {
            const ResourceIdentity closed_key = MakeKey(99000ull, 1);
            Check(index.CloseIdentity(closed_key), "S4 关闭新身份");
            ResourceUseSet probe;
            CommandOwner probe_owner = MakeOwner(4001ull, 1);
            Check(probe.Open(probe_owner, 8u, true, "r7-close-probe"), "S4 探针集合 Open");
            probe.BindUseIndex(&index);
            Check(probe.BeginRecording().Ok(), "S4 探针集合录制");
            ResourceLease blocked;
            const FrameDiag diag = probe.AddUse(closed_key, ResourceUsage::Read, blocked);
            if (diag.status == FrameSubmitStatus::Rejected &&
                diag.reason && strcmp(diag.reason, "identity-closing-no-new-use") == 0 &&
                probe.GetActiveUseCount() == 0u)
                ++close_rejects;
            probe.RequestDiscard("r7-close-probe-cleanup");
            probe.ConfirmDiscard(probe_owner, "r7-close-probe-cleanup");
            Check(index.ReopenIdentity(closed_key), "S4 探针关闭可撤销");
        }

        Check(cycle_ok, "S4 1024 次覆盖/关闭/换代循环必须全部成功");
        Check(generation_changes == kCount * 2u, "S4 每轮都必须换代两次");
        Check(close_rejects == 1u, "S4 闭入期间新用途必须被拒绝且不留下状态");
        Check(set.GetActiveUseCount() == kCount, "S4 循环后活跃数仍为 1024");
        Check(index.GetStats().live_entries == kCount, "S4 循环后索引条目仍为 1024");

        Check(set.EndRecording().Ok(), "S4 EndRecording");
        Check(set.RequestDiscard("r7-cross1024-cleanup").Ok(), "S4 丢弃请求");
        Check(set.ConfirmDiscard(owner, "r7-cross1024-cleanup").Ok(), "S4 所有者确认丢弃");
        Check(index.GetStats().live_entries == 0u, "S4 丢弃后索引清零");

        GLogInfo(u8"[R7-SCALE] cross1024 cycles=%u generation_changes=%u queries=%d",
                 kCount, generation_changes, total_queries);
    }

    // ── A1：4096 规模失败回滚与闭入竞态 ───────────────────────────────────
    struct CloseOnBarrier
    {
        ResourceUseIndex *index = nullptr;
        ResourceIdentity key;
    };

    void CloseOnBarrierThunk(void *user)
    {
        CloseOnBarrier *ctx = static_cast<CloseOnBarrier *>(user);
        ctx->index->CloseIdentity(ctx->key);
    }

    void TestAtomicityFailureRollback()
    {
        ResourceUseIndex index;
        ResourceUseSet set;
        CommandOwner owner = MakeOwner(5000ull, 1);
        ResourceUseSetOptions opt;
        opt.initial_reserve = 2u;
        opt.hard_budget     = 0u;
        set.BindUseIndex(&index);
        Check(set.Open(owner, opt, true, "r7-atomic"), "A1 Open");
        Check(set.BeginRecording().Ok(), "A1 BeginRecording");

        constexpr uint32 kBase = 4095u;
        bool base_ok = true;
        for (uint32 i = 0; i < kBase; ++i)
        {
            ResourceLease lease;
            base_ok = Check(set.AddUse(MakeKey(90000ull + i, 1), ResourceUsage::Read, lease).Ok(),
                            "A1 4095 项前置登记") && base_ok;
        }
        Check(base_ok, "A1 前置满规模登记");
        Check(index.GetStats().live_entries == kBase, "A1 前置索引条目 4095");

        const ResourceIdentity last = MakeKey(90000ull + kBase, 1);

        set.SetAllocationFailureForTesting(true, false);
        ResourceLease failed;
        FrameDiag diag = set.AddUse(last, ResourceUsage::Read, failed);
        set.SetAllocationFailureForTesting(false, false);

        Check(diag.status == FrameSubmitStatus::Blocked &&
              diag.reason && strcmp(diag.reason, "use-alloc-failed") == 0,
              "A1 数组分配失败必须 Blocked");
        Check(set.GetActiveUseCount() == kBase, "A1 数组失败不得改变活跃数");
        Check(index.GetStats().live_entries == kBase, "A1 数组失败不得污染索引");
        ResourceUsage u = ResourceUsage::Write;
        uint32 cl = 0;
        Check(!set.QueryUse(last, u, cl), "A1 数组失败不得留下用途");
        Check(!failed.IsValid(), "A1 失败不得交出有效租约");

        set.SetAllocationFailureForTesting(false, true);
        diag = set.AddUse(last, ResourceUsage::Read, failed);
        set.SetAllocationFailureForTesting(false, false);

        Check(diag.status == FrameSubmitStatus::Blocked &&
              diag.reason && strcmp(diag.reason, "use-alloc-failed") == 0,
              "A1 身份表分配失败必须 Blocked");
        Check(set.GetActiveUseCount() == kBase, "A1 身份表失败不得改变活跃数");
        Check(index.GetStats().live_entries == kBase, "A1 身份表失败不得污染索引");
        Check(!set.QueryUse(last, u, cl), "A1 身份表失败不得留下用途");

        Check(set.AddUse(last, ResourceUsage::Read, failed).Ok(), "A1 清除故障后必须可重试成功");
        Check(set.GetActiveUseCount() == kBase + 1u, "A1 重试成功后活跃数为 4096");
        Check(index.GetStats().live_entries == kBase + 1u, "A1 重试成功后索引为 4096");

        Check(set.RequestDiscard("r7-atomic-cleanup").Ok(), "A1 丢弃请求");
        Check(set.ConfirmDiscard(owner, "r7-atomic-cleanup").Ok(), "A1 确认丢弃");
        Check(index.GetStats().live_entries == 0u, "A1 清理后索引清零");

        // 闭入竞态：登记前身份被闭入 ⇒ 本地状态与索引都必须整体回滚。
        ResourceUseIndex race_index;
        ResourceUseSet race;
        CommandOwner race_owner = MakeOwner(5001ull, 1);
        race.BindUseIndex(&race_index);
        Check(race.Open(race_owner, 16u, true, "r7-atomic-race"), "A1 竞态 Open");
        Check(race.BeginRecording().Ok(), "A1 竞态 BeginRecording");

        ResourceLease anchor;
        Check(race.AddUse(MakeKey(91000ull, 1), ResourceUsage::Read, anchor).Ok(),
              "A1 竞态既有用途");
        Check(race_index.GetStats().live_entries == 1u, "A1 竞态前置索引 1");

        const ResourceIdentity closing_key = MakeKey(91001ull, 1);
        CloseOnBarrier ctx;
        ctx.index = &race_index;
        ctx.key   = closing_key;
        race.SetPreRegisterBarrierForTesting(CloseOnBarrierThunk, &ctx);

        ResourceLease refused;
        diag = race.AddUse(closing_key, ResourceUsage::Read, refused);
        race.SetPreRegisterBarrierForTesting(nullptr, nullptr);

        Check(diag.status == FrameSubmitStatus::Rejected &&
              diag.reason && strcmp(diag.reason, "identity-closing-no-new-use") == 0,
              "A1 登记前闭入必须整体拒绝");
        Check(race.GetActiveUseCount() == 1u, "A1 闭入拒绝必须回滚本地用途");
        Check(!race.QueryUse(closing_key, u, cl), "A1 闭入拒绝不得留下目标用途");
        Check(race_index.GetStats().live_entries == 1u, "A1 闭入拒绝不得留下索引登记");
        Check(!refused.IsValid(), "A1 闭入拒绝不得交出有效租约");
        Check(race.IsUsePoisoned(), "A1 闭入拒绝后录制必须保持 poisoned");

        race.RequestDiscard("r7-atomic-race-cleanup");
        race.ConfirmDiscard(race_owner, "r7-atomic-race-cleanup");
        Check(race_index.GetStats().live_entries == 0u, "A1 竞态清理后索引清零");

        GLogInfo(u8"[R7-ATOMIC] rollback_4096=ok barrier_close=ok");
    }

    // ── R1：退休反例 ─────────────────────────────────────────────────────
    struct R7FakeBuffer : BufferOwner
    {
        int *destroy_counter = nullptr;

        R7FakeBuffer(int *counter) : destroy_counter(counter)
        {
            buffer_kind = BufferKind::Index;
        }

        ~R7FakeBuffer() override
        {
            if (destroy_counter)
                ++*destroy_counter;
        }
    };

    R7FakeBuffer * NewPayload(int *counter)
    {
        return new R7FakeBuffer(counter);
    }

    struct R7RetireFixture
    {
        BufferSlotMap               slots;
        DeferredRetirementQueue     retirement_queue;
        BufferRetireRing            ring;
        ResourceHolderRegistry<BufferTag> holders;
        ResourceDependencyGraph     graph;
        BufferLifecycleBook         book;
        ResourceUseIndex            index;
        BufferManager              *manager = nullptr;

        uint64 domain = 0;

        R7RetireFixture() : ring(slots, retirement_queue, false) {}

        ~R7RetireFixture()
        {
            if (manager)
                BufferManagerTestAccess::Destroy(manager);
        }

        bool Init()
        {
            domain = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

            if (domain == 0 || !slots.BindDomain(domain))
                return false;

            if (!book.Bind(graph, domain))
                return false;

            manager = BufferManagerTestAccess::Create(nullptr);
            if (!manager)
                return false;

            manager->SetBufferSlots(&slots);
            manager->SetBufferRetireRing(&ring);
            manager->SetBufferHolders(&holders);
            manager->SetBufferLifecycle(&book);
            manager->SetBufferUseIndexForTesting(&index);
            return true;
        }

        BufferHandle Register(BufferOwner *payload)
        {
            return BufferManagerTestAccess::RegisterManaged(manager, payload);
        }
    };

    struct R7CommandBuffer
    {
        ResourceUseSet     set;
        CommandOwner       owner{};
        UseSetReservation  reservation{};
        ResourceLease      lease{};

        bool Begin(const BufferOwner *payload, const uint64 owner_id,
                   ResourceUseIndex *index, const bool resubmit)
        {
            owner.id         = owner_id;
            owner.generation = 1;

            if (!set.Open(owner, 8u, resubmit, "r7-cb"))
                return false;

            set.BindUseIndex(index);

            if (!set.BeginRecording().Ok())
                return false;

            return set.AddUse(payload->GetResourceIdentity(), ResourceUsage::Read, lease).Ok();
        }

        bool Submit(const GpuSubmissionToken &token)
        {
            if (!set.EndRecording().Ok())
                return false;
            if (!set.PrepareSubmit(reservation).Ok())
                return false;

            set.CommitSubmit(reservation, token);
            return true;
        }
    };

    void TestRetirementCounterexample()
    {
        R7RetireFixture f;
        if (!Check(f.Init(), "R1 夹具必须初始化成功"))
            return;

        f.manager->SetQuiesceProvenForTesting(true);

        int destroyed_a = 0;
        R7FakeBuffer *const payload_a = NewPayload(&destroyed_a);
        const BufferHandle handle_a = f.Register(payload_a);
        const ResourceIdentity id_a = payload_a->GetResourceIdentity();

        Check(handle_a.IsValid(), "R1 A 登记必须成功");
        Check(f.index.DeclareFullCoverage(id_a), "R1 A 覆盖声明必须成功");

        R7CommandBuffer cb1;
        R7CommandBuffer cb2;
        Check(cb1.Begin(payload_a, 6001ull, &f.index, true), "R1 CB1 持有 A");
        Check(cb2.Begin(payload_a, 6002ull, &f.index, true), "R1 CB2 持有 A");

        UseIndexReport report;
        Check(f.index.Query(id_a, report) == UseIndexVerdict::Pending,
              "R1 CB1/CB2 持有期间必须为 Pending");
        Check(report.indexed_sets == 2u && report.recording == 2u,
              "R1 索引必须记录两条录制中持有");

        // 关闭 A（受理退休并闭入用途准入）。
        Check(f.manager->ReleaseIBO(handle_a) == BufferReleaseStatus::Accepted,
              "R1 有持有者时关闭必须停在 Accepted");
        Check(f.book.IsRetireRequested(handle_a), "R1 退休意图必须已受理");
        Check(f.index.IsIdentityClosed(id_a), "R1 关闭必须闭入用途准入");
        Check(f.slots.IsAlive(handle_a) && destroyed_a == 0,
              "R1 关闭不等于物理销毁");

        // CB1 提交并证明完成；CB2 丢弃并由所有者确认。
        Check(cb1.Submit(MakeToken(7u, 1u)), "R1 CB1 提交成功");
        Check(cb1.set.ReportCompletion(7u, 1u, DependencyCompletion::Complete).Ok(),
              "R1 CB1 完成证明被受理");

        Check(cb2.set.RequestDiscard("r1-cb2-discard").Ok(), "R1 CB2 丢弃请求");
        Check(cb2.set.ConfirmDiscard(cb2.owner, "r1-cb2-discard").Ok(),
              "R1 CB2 所有者确认丢弃");

        // 可重提交 CB1 完成后仍持有用途 ⇒ 不得退休。
        Check(cb1.set.HasLiveUses(), "R1 可重提交 CB1 完成后仍保活");
        Check(f.index.Query(id_a, report) == UseIndexVerdict::Pending,
              "R1 CB2 丢弃但 CB1 完成未 reset 时必须仍为 Pending");
        Check(report.resubmittable >= 1u, "R1 报告必须指出仍有可重提交持有者");

        f.manager->PumpBufferRetirement(nullptr, nullptr);
        Check(f.slots.IsAlive(handle_a) && destroyed_a == 0,
              "R1 可重提交完成但未 Reset 时不得退休或销毁");

        Check(f.manager->RetireIBO(handle_a, MakeToken(1u, 1u), "r1-retry") !=
                  BufferRetireRing::RetireResult::Retired,
              "R1 带凭据退休也不得越过未 Reset 的持有者");
        Check(f.slots.IsAlive(handle_a) && destroyed_a == 0,
              "R1 带凭据重试后身份与载荷必须保留");

        // CB1 所有者在证明完成后 Reset：用途被没收。
        Check(cb1.set.BeginClosing().Ok(), "R1 CB1 关闭重提交入口");
        Check(cb1.set.ConfirmReset(cb1.owner, "r1-reset").Ok(),
              "R1 CB1 所有者确认 Reset");
        Check(!cb1.set.HasLiveUses(), "R1 Reset 后用途必须释放");
        Check(f.index.Query(id_a, report) == UseIndexVerdict::Empty,
              "R1 全部持有没收且覆盖完整时必须为 Empty");

        const BufferLifecycleStats before = f.book.GetStats();
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(handle_a), "R1 Reset 后身份必须失效");
        Check(destroyed_a == 1, "R1 Reset 后必须恰好物理销毁一次");

        const BufferLifecycleStats after = f.book.GetStats();
        Check(after.retired == before.retired + 1u,
              "R1 本次泵动必须恰好退休一次");
        Check(after.pending == 0u, "R1 退休后不得残留待办");

        // 再次泵动/请求不得二次退休。
        f.manager->PumpBufferRetirement(nullptr, nullptr);
        Check(destroyed_a == 1, "R1 重复泵动不得二次销毁");
        Check(!f.slots.IsAlive(handle_a), "R1 重复泵动后身份仍失效");

        // 同槽新代际：A 的槽位回收后登记新资源，必须得到同槽更高代际且不受影响。
        int destroyed_b = 0;
        R7FakeBuffer *const payload_b = NewPayload(&destroyed_b);
        const BufferHandle handle_b = f.Register(payload_b);
        const ResourceIdentity id_b = payload_b->GetResourceIdentity();

        Check(handle_b.IsValid(), "R1 同槽新代际登记必须成功");
        Check(handle_b.Index() == handle_a.Index(),
              "R1 回收槽位必须按同槽复用");
        Check(handle_b.Generation() > handle_a.Generation(),
              "R1 同槽必须换代际");
        Check(!SameResourceIdentity(id_a, id_b), "R1 新代际身份必须不同于 A");
        Check(f.slots.IsAlive(handle_b) && destroyed_b == 0,
              "R1 新代际不得受 A 退休影响");

        // 新代际按自己的证据链正常退休一次，不绑定 A 的退休计数。
        Check(f.index.DeclareFullCoverage(id_b), "R1 B 覆盖声明");
        const BufferReleaseStatus b_status = f.manager->ReleaseIBO(handle_b);
        Check(b_status == BufferReleaseStatus::Accepted ||
              b_status == BufferReleaseStatus::Released,
              "R1 B 关闭必须被受理或当轮释放");
        f.manager->PumpBufferRetirement(nullptr, nullptr);
        Check(!f.slots.IsAlive(handle_b) && destroyed_b == 1,
              "R1 B 退休必须恰好销毁一次");
        Check(f.book.GetStats().retired == after.retired + 1u,
              "R1 新代际退休独立计数");

        GLogInfo(u8"[R7-RETIRE] cb1_cb2_hold=ok close=ok submit_discard=ok "
                 u8"resubmit_hold=ok reset_retire_once=ok new_generation=ok "
                 u8"a_slot=%u a_gen=%u b_slot=%u b_gen=%u",
                 handle_a.Index(), handle_a.Generation(),
                 handle_b.Index(), handle_b.Generation());
    }
    struct R7StatsWriter : public hgl::Thread
    {
        ResourceUseIndex *index = nullptr;
        ResourceUseSet *set = nullptr;
        uint64 base = 0;
        uint32 count = 0;
        hgl::atom_int *done = nullptr;
        hgl::atom_int started{0};
        bool ok = true;

        bool Execute() override
        {
            started.store(1);
            for (uint32 i = 0; i < count; ++i)
            {
                const ResourceIdentity key = MakeKey(base + i, 1u);
                const bool first = index->Register(set, key, 0u, nullptr, false);
                const bool duplicate = index->Register(set, key, 0u, nullptr, false);
                if (!first || !duplicate || !index->DeclareFullCoverage(key))
                    ok = false;
                index->Unregister(set, key);
                index->Forget(key);
                if ((i & 63u) == 0u)
                    hgl::SleepSecond(0.00001);
            }
            done->fetch_add(1);
            return false;
        }
    };

    struct R7StatsReader : public hgl::Thread
    {
        ResourceUseIndex *index = nullptr;
        hgl::atom_int *done = nullptr;
        int writers = 0;
        hgl::atom_int started{0};
        hgl::atom_int ready{0};
        int reads = 0;
        bool monotonic = true;

        bool Execute() override
        {
            started.store(1);
            uint64 previous_registers = 0;
            uint64 previous_forgets = 0;
            while (done->load() < writers)
            {
                const ResourceUseIndex::Stats stats = index->GetStats();
                if (stats.register_calls < previous_registers || stats.forget_calls < previous_forgets)
                    monotonic = false;
                previous_registers = stats.register_calls;
                previous_forgets = stats.forget_calls;
                ++reads;
                ready.store(1);
                hgl::SleepSecond(0.00001);
            }
            return false;
        }
    };

    void TestIndexStatsCoverage()
    {
        {
            ResourceUseIndex index(1);
            ResourceUseSet set;
            const ResourceIdentity k1 = MakeKey(91001u, 1u);
            const ResourceIdentity k2 = MakeKey(91002u, 1u);
            const ResourceIdentity k3 = MakeKey(91003u, 1u);
            bool closed = true;

            Check(!index.Register(nullptr, k1, 0u, &closed),
                  "统计口径：空集合登记必须拒绝");
            Check(!closed, "统计口径：拒绝登记时必须清除闭入回填");
            Check(!index.Register(&set, ResourceIdentity(), 0u, nullptr, false),
                  "统计口径：无效身份登记必须拒绝");

            ResourceUseIndex::Stats stats = index.GetStats();
            Check(stats.register_calls == 2u && stats.rejected_invalid == 2u &&
                  stats.rejected_sealed == 0u && stats.rejected_capacity == 0u &&
                  stats.registered == 0u,
                  "统计口径：非法输入与封存拒绝分开归因");

            Check(index.Register(&set, k1, 0u), "统计口径：首条登记成功");
            Check(index.Register(&set, k1, 0u), "统计口径：同集合同身份重复登记幂等");
            Check(!index.Register(&set, k2, 0u, nullptr, false),
                  "统计口径：容量上限必须拒绝新身份");

            Check(index.DeclareFullCoverage(k1), "统计口径：k1 覆盖声明");
            index.Unregister(&set, k1);
            index.Forget(k1);
            index.SetAllocationFailureForTesting(true);
            Check(!index.Register(&set, k3, 0u, nullptr, false),
                  "统计口径：分配失败必须拒绝登记");
            index.SetAllocationFailureForTesting(false);
            Check(index.Register(&set, k3, 0u), "统计口径：恢复分配后可登记");
            Check(index.DeclareFullCoverage(k3), "统计口径：k3 覆盖声明");
            index.UnregisterSet(&set);
            index.Forget(k3);

            stats = index.GetStats();
            const uint64 accounted = stats.registered + stats.deduplicated +
                stats.rejected_invalid + stats.rejected_sealed + stats.rejected_capacity;
            Check(stats.register_calls == 7u && stats.registered == 2u &&
                  stats.deduplicated == 1u && stats.rejected_capacity == 2u &&
                  stats.rejected_invalid == 2u && stats.rejected_sealed == 0u &&
                  accounted == stats.register_calls,
                  "统计口径：每次登记尝试恰好归入成功、去重或一种拒绝");
            Check(stats.unregistered == 2u && stats.forget_calls == 2u &&
                  stats.forgotten == 2u && stats.live_entries == 0u &&
                  stats.capacity == 1u,
                  "统计口径：注销、Forget 与实际删除计数一致");
        }

        {
            ResourceUseIndex index;
            ResourceUseSet set;
            ResourceVersionAuthority authority;
            const ResourceIdentity members[1] = { MakeKey(92001u, 1u) };
            ResourceVersionCredential build;
            Check(authority.BeginBuild(members, 1u, index, build).Ok(),
                  "统计口径：版本封存夹具必须成功");

            bool closed = true;
            Check(!index.Register(&set, members[0], 0u, &closed, false),
                  "统计口径：封存成员登记必须拒绝");
            Check(!closed, "统计口径：封存拒绝不得声称身份已闭入");
            index.Forget(members[0]);

            const ResourceUseIndex::Stats stats = index.GetStats();
            Check(stats.register_calls == 1u && stats.forget_calls == 1u &&
                  stats.rejected_sealed == 2u && stats.rejected_invalid == 0u &&
                  stats.rejected_capacity == 0u && stats.registered == 0u,
                  "统计口径：公共入口的封存拒绝也必须计入并单独归因");
            Check(authority.AbortBuild(build).Ok(), "统计口径：封存夹具必须清理");
        }
    }

    void TestIndexStatsConcurrentReadWrite()
    {
        constexpr uint32 kPerWriter = 2000u;
        ResourceUseIndex index;
        ResourceUseSet sets[2];
        hgl::atom_int done{0};

        R7StatsReader reader;
        reader.index = &index;
        reader.done = &done;
        reader.writers = 2;
        Check(reader.Start(), "统计并发：读取线程必须启动");
        const double reader_deadline = GetMonotonicSec() + 5.0;
        while ((reader.started.load() == 0 || reader.ready.load() == 0) &&
               GetMonotonicSec() < reader_deadline)
            hgl::SleepSecond(0.001);
        Check(reader.started.load() != 0 && reader.ready.load() != 0,
              "统计并发：读取线程必须实际完成首次快照");

        R7StatsWriter writers[2];
        for (int i = 0; i < 2; ++i)
        {
            writers[i].index = &index;
            writers[i].set = &sets[i];
            writers[i].base = 93000ull + static_cast<uint64>(i) * kPerWriter;
            writers[i].count = kPerWriter;
            writers[i].done = &done;
            Check(writers[i].Start(), "统计并发：写入线程必须启动");
        }
        for (int i = 0; i < 2; ++i)
            WaitThreadOrExit(writers[i], "统计并发：写入线程必须在限时内结束");
        WaitThreadOrExit(reader, "统计并发：读取线程必须在限时内结束");

        bool writers_ok = true;
        for (int i = 0; i < 2; ++i)
            writers_ok = writers[i].ok && writers_ok;
        Check(writers_ok, "统计并发：登记、去重与注销必须全部成功");
        Check(reader.reads > 0 && reader.monotonic,
              "统计并发：锁内快照必须实际执行且计数单调");

        const ResourceUseIndex::Stats stats = index.GetStats();
        Check(stats.register_calls == static_cast<uint64>(kPerWriter) * 4ull &&
              stats.registered == static_cast<uint64>(kPerWriter) * 2ull &&
              stats.deduplicated == static_cast<uint64>(kPerWriter) * 2ull &&
              stats.unregistered == static_cast<uint64>(kPerWriter) * 2ull &&
              stats.forget_calls == static_cast<uint64>(kPerWriter) * 2ull &&
              stats.forgotten == static_cast<uint64>(kPerWriter) * 2ull &&
              stats.live_entries == 0u && stats.rejected_invalid == 0u &&
              stats.rejected_sealed == 0u && stats.rejected_capacity == 0u,
              "统计并发：无丢失或重复计数，结束后索引归零");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceAcceptanceR7"));

    TestSingleCommandBufferScale();
    TestThreeCommandBuffers400();
    TestThirtyThreeSetsSameResource();
    TestCross1024ConcurrentOverwriteCloseGeneration();
    TestAtomicityFailureRollback();
    TestRetirementCounterexample();
    TestIndexStatsCoverage();
    TestIndexStatsConcurrentReadWrite();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceAcceptanceR7: %d 项失败 / %d 项检查 ===",
                  g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceAcceptanceR7: %d 项全部通过 ===", g_passed);
    return 0;
}
