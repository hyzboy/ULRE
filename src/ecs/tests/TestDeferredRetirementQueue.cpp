// TestDeferredRetirementQueue.cpp —— P3-1：延迟退役队列的三态纪律（纯 CPU）
//
// 本测试的全部意义是钉住一条纪律：**只有 Complete 允许释放**。
//   Pending  → 保留（还没到水位）
//   Unknown  → 保留并计数（无法判定，绝不猜）
//   无 token → 拒绝入队（永远无法证明完成，收下等于假装能证明）
//
// 用假判定器把三种状态独立驱动，不需要设备。生产判定器
// `DeviceQueueCompletionOracle` 的映射在本文件末尾用**真实 SubmissionTracker**
// 逐支驱动（R3 `rh3-completion-query`）：伪造凭据 / 跨队列 / 代际失配 /
// wrapper 注销 / 记录回收 / 设备丢失，只有合法 Complete 允许释放。
//
// 运行：`TestDeferredRetirementQueue`，退出码 0 = 全部通过。

#include <hgl/vk/DeferredRetirementQueue.h>
#include <hgl/vk/DeviceQueueCompletionOracle.h>
#include <hgl/vk/VKSubmissionTracker.h>
#include <hgl/core/ResourceReleaseContext.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::graph;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestDeferredRetirementQueue 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 假判定器：按 token.submit_serial 决定结果，便于逐条精确驱动。
    class ScriptedOracle final : public SubmissionCompletionOracle
    {
    public:

        uint64 complete_through = 0;
        bool   report_unknown   = false;

        SubmissionCompletion Query(const GpuSubmissionToken &token) const override
        {
            if (report_unknown)
                return SubmissionCompletion::Unknown;

            return (token.submit_serial <= complete_through)
                ? SubmissionCompletion::Complete
                : SubmissionCompletion::Pending;
        }
    };

    GpuSubmissionToken MakeToken(const uint64 serial)
    {
        GpuSubmissionToken token;
        token.queue_instance    = 11;
        token.device_generation = 3;
        token.submit_serial     = serial;
        token.fence_index       = static_cast<uint32>(serial & 1u);
        token.submitted         = 1;
        return token;
    }

    /// 释放回调的记录点
    int  g_released_count = 0;
    void *g_last_owner    = nullptr;
    void *g_last_payload  = nullptr;

    void CountingRelease(void *owner, void *payload)
    {
        ++g_released_count;
        g_last_owner   = owner;
        g_last_payload = payload;
    }

    void ResetReleaseProbe()
    {
        g_released_count = 0;
        g_last_owner = nullptr;
        g_last_payload = nullptr;
    }

    // ── 入队拒绝规则 ─────────────────────────────────────────────────────
    void TestEnqueueRejections()
    {
        DeferredRetirementQueue queue;
        int dummy_payload = 0;
        int dummy_owner   = 0;

        Check(!queue.Enqueue(nullptr, &dummy_owner, CountingRelease, MakeToken(1)),
              "P3-1 空载荷必须被拒");
        Check(!queue.Enqueue(&dummy_payload, &dummy_owner, nullptr, MakeToken(1)),
              "P3-1 无释放回调必须被拒");
        Check(!queue.Enqueue(&dummy_payload, &dummy_owner, CountingRelease, GpuSubmissionToken()),
              "P3-1 无效 token 必须被拒（永远无法证明完成）");

        const auto stats = queue.GetStats();
        Check(2ull == stats.rejected_no_release,
              "P3-1 空载荷与无回调各计一次（共 2 次拒绝）");
        Check(1ull == stats.rejected_no_token, "P3-1 无效 token 必须单独计数");
        Check(0u == queue.PendingCount(), "P3-1 被拒的条目不得进入队列");
        Check(0ull == stats.total_enqueued, "P3-1 被拒的条目不得计入入队数");
    }

    // ── 三态 ─────────────────────────────────────────────────────────────
    void TestOnlyCompleteReleases()
    {
        ResetReleaseProbe();

        DeferredRetirementQueue queue;
        ScriptedOracle oracle;

        int payload_a = 0, payload_b = 0, payload_c = 0;
        int owner = 0;

        Check(queue.Enqueue(&payload_a, &owner, CountingRelease, MakeToken(1), "a"), "P3-1 入队 a");
        Check(queue.Enqueue(&payload_b, &owner, CountingRelease, MakeToken(2), "b"), "P3-1 入队 b");
        Check(queue.Enqueue(&payload_c, &owner, CountingRelease, MakeToken(3), "c"), "P3-1 入队 c");
        Check(3u == queue.PendingCount(), "P3-1 三条必须都在队列里");

        // 水位 0：一条都不许放
        oracle.complete_through = 0;
        Check(0 == queue.Pump(&oracle), "P3-1 无已完成提交时必须一条都不释放");
        Check(3u == queue.PendingCount(), "P3-1 Pending 必须保留");
        Check(0 == g_released_count, "P3-1 不得调用释放回调");

        // 水位 1：只放 serial <= 1
        oracle.complete_through = 1;
        Check(1 == queue.Pump(&oracle), "P3-1 水位 1 必须只释放 1 条");
        Check(&payload_a == g_last_payload, "P3-1 释放的必须是 a（payload 正确）");
        Check(&owner == g_last_owner, "P3-1 释放回调必须收到登记的 owner");
        Check(2u == queue.PendingCount(), "P3-1 其余两条必须保留");

        // 未知：一条都不许放，且必须计数
        oracle.report_unknown = true;
        const uint64 unknown_before = queue.GetStats().unknown_kept;
        Check(0 == queue.Pump(&oracle), "P3-1 Unknown 必须一条都不释放");
        Check(2u == queue.PendingCount(), "P3-1 Unknown 必须保留记录");
        Check(queue.GetStats().unknown_kept == unknown_before + 2,
              "P3-1 两条 Unknown 必须各计一次");

        // 恢复：水位 3 一次放完
        oracle.report_unknown = false;
        oracle.complete_through = 3;
        Check(2 == queue.Pump(&oracle), "P3-1 水位追平后必须释放剩余全部");
        Check(0u == queue.PendingCount(), "P3-1 队列必须清空");
        Check(3 == g_released_count, "P3-1 三条必须各释放一次（不得重复释放）");

        const auto stats = queue.GetStats();
        Check(3ull == stats.total_enqueued, "P3-1 入队计数必须为 3");
        Check(3ull == stats.total_released, "P3-1 释放计数必须为 3");
    }

    // ── 没有判定器 ⇒ 不许释放 ────────────────────────────────────────────
    void TestNullOracleKeepsEverything()
    {
        ResetReleaseProbe();

        DeferredRetirementQueue queue;
        int payload = 0, owner = 0;

        queue.Enqueue(&payload, &owner, CountingRelease, MakeToken(9));

        Check(0 == queue.Pump(nullptr), "P3-1 无判定器时不得释放");
        Check(1u == queue.PendingCount(), "P3-1 无判定器时必须保留");
        Check(0 == g_released_count, "P3-1 无判定器时不得调用释放回调");
    }

    // ── 关闭期取出全部剩余（不回调）──────────────────────────────────────
    void TestDrainHandsOffEverything()
    {
        ResetReleaseProbe();

        DeferredRetirementQueue queue;
        int a = 0, b = 0, owner = 0;

        queue.Enqueue(&a, &owner, CountingRelease, MakeToken(1));
        queue.Enqueue(&b, &owner, CountingRelease, MakeToken(2));

        ValueArray<DeferredRetirementQueue::Record> out;
        queue.Drain(out);

        Check(2 == out.GetCount(), "P3-1 Drain 必须交出全部剩余记录");
        Check(0u == queue.PendingCount(), "P3-1 Drain 后队列必须为空");
        Check(0 == g_released_count, "P3-1 Drain 不得调用释放回调（关闭点由调用方统一处置）");
        Check(nullptr != out[0].release, "P3-1 交出的记录必须保留释放回调（供调用方对账）");
    }

    // ── 泵动不得跳过被换位的条目 ─────────────────────────────────────────
    void TestPumpDoesNotSkipSwappedRecords()
    {
        ResetReleaseProbe();

        /// 只认指定 serial 的判定器：用来制造「中间元素先完成」的删除顺序。
        class SetOracle final : public SubmissionCompletionOracle
        {
        public:
            uint64 complete_serials[8] = {};
            int    count = 0;

            SubmissionCompletion Query(const GpuSubmissionToken &token) const override
            {
                for (int i = 0; i < count; ++i)
                    if (complete_serials[i] == token.submit_serial)
                        return SubmissionCompletion::Complete;

                return SubmissionCompletion::Pending;
            }
        };

        DeferredRetirementQueue queue;
        SetOracle oracle;

        int a = 0, b = 0, c = 0, d = 0, owner = 0;
        queue.Enqueue(&a, &owner, CountingRelease, MakeToken(1));
        queue.Enqueue(&b, &owner, CountingRelease, MakeToken(2));
        queue.Enqueue(&c, &owner, CountingRelease, MakeToken(3));
        queue.Enqueue(&d, &owner, CountingRelease, MakeToken(4));

        // 只放偶数号：倒序遍历会连续 DeleteSwap，若实现是正序就地删除就会跳过元素。
        oracle.complete_serials[0] = 2;
        oracle.complete_serials[1] = 4;
        oracle.count = 2;

        Check(2 == queue.Pump(&oracle), "P3-1 只完成 2/4 时必须恰好释放 2 条");
        Check(2u == queue.PendingCount(), "P3-1 剩余 1/3 必须保留");

        // 再泵一次：这两条仍未完成，不得重复释放
        Check(0 == queue.Pump(&oracle), "P3-1 未完成的条目不得重复释放");
        Check(2u == queue.PendingCount(), "P3-1 剩余条目必须仍保留");

        oracle.complete_serials[0] = 1;
        oracle.complete_serials[1] = 3;
        Check(2 == queue.Pump(&oracle), "P3-1 剩余两条完成后必须释放");

        Check(4 == g_released_count, "P3-1 四条必须各释放一次（泵动不得跳过被换位的条目）");
        Check(0u == queue.PendingCount(), "P3-1 全部释放后队列必须为空");
    }
    // ── 生产判定器：没有队列 ⇒ 一律 Unknown（fail-closed）────────────────
    void TestDeviceOracleWithoutQueueIsUnknown()
    {
        ResetReleaseProbe();

        DeferredRetirementQueue queue;
        const DeviceQueueCompletionOracle oracle(nullptr);

        int payload = 0, owner = 0;
        queue.Enqueue(&payload, &owner, CountingRelease, MakeToken(1), "no-device");

        Check(SubmissionCompletion::Unknown == oracle.Query(MakeToken(1)),
              "P3-1 无队列的生产判定器必须回答 Unknown（不得猜 Pending/Complete）");
        Check(0 == queue.Pump(&oracle), "P3-1 Unknown 不得释放任何资源");
        Check(1u == queue.PendingCount(), "P3-1 资源必须保留");
    }
    // ── Q7：Query 回调触发记录表扩容（rh2-retirement-pump）───────────────
    //
    // Query 是虚回调：判定期间可以反过来入队/预留，记录表因此重分配。
    // 泵动若持有指向表内元素的引用跨过 Query，引用和传给 Query 的 token
    // 实参都会指向已释放的存储。这里用「载荷自带计数」钉住恰好一次：
    // 扩容后既不得丢记录，也不得把同一条释放两次。

    /// 释放回调：把载荷自带的计数 +1（恰好一次销毁的可判定证据）。
    void HitRelease(void *, void *payload)
    {
        ++(*static_cast<int *>(payload));
    }

    /// 判定时入队的判定器：制造 Query 期间的记录表重分配。
    class GrowingQueryOracle final : public SubmissionCompletionOracle
    {
    public:

        DeferredRetirementQueue *queue       = nullptr;
        int                     *spare       = nullptr;
        mutable int              spare_left  = 0;
        bool                     use_reserve = false;
        mutable uint64           next_serial = 100;

        SubmissionCompletion Query(const GpuSubmissionToken &) const override
        {
            if (spare_left > 0)
            {
                --spare_left;

                if (use_reserve)
                {
                    DeferredRetirementQueue::RetirementReservation ticket;

                    if (queue->Reserve(ticket, 7, 1))
                        queue->CommitReservation(ticket, 7, 1, spare + spare_left, nullptr,
                                                 HitRelease, MakeToken(next_serial));
                }
                else
                {
                    queue->Enqueue(spare + spare_left, nullptr, HitRelease, MakeToken(next_serial));
                }

                ++next_serial;
            }

            return SubmissionCompletion::Complete;
        }
    };

    void TestQueryCallbackGrowsQueue()
    {
        // mode 0：Enqueue 扩容；mode 1：Reserve 扩容（另一条分配路径）。
        for (int mode = 0; mode < 2; ++mode)
        {
            int hits[8] = {};

            DeferredRetirementQueue queue;
            GrowingQueryOracle      oracle;

            oracle.queue       = &queue;
            oracle.spare       = hits + 4;
            oracle.spare_left  = 4;
            oracle.use_reserve = (mode == 1);

            for (int i = 0; i < 4; ++i)
                Check(queue.Enqueue(hits + i, nullptr, HitRelease, MakeToken(i + 1)),
                      "Q7 前置：初始四条必须入队");

            Check(4 == queue.Pump(&oracle), "Q7 Query 中扩容不得漏项（首轮恰好释放 4 条）");
            Check(4u == queue.PendingCount(), "Q7 回调追加的四条必须延后一轮（不得丢）");

            bool initial_once = true, appended_untouched = true;
            for (int i = 0; i < 4; ++i)
            {
                if (hits[i] != 1)
                    initial_once = false;
                if (hits[4 + i] != 0)
                    appended_untouched = false;
            }
            Check(initial_once, "Q7 首轮四条必须各释放恰好一次");
            Check(appended_untouched, "Q7 回调追加的四条首轮不得被释放");

            Check(4 == queue.Pump(&oracle), "Q7 第二轮必须释放追加的四条");
            Check(0u == queue.PendingCount(), "Q7 两轮后队列必须清空");

            bool all_once = true;
            for (int i = 0; i < 8; ++i)
                if (hits[i] != 1)
                    all_once = false;
            Check(all_once, "Q7 八条载荷必须各销毁恰好一次");
            Check(8ull == queue.GetStats().total_enqueued, "Q7 入队计数必须为 8");
            Check(8ull == queue.GetStats().total_released, "Q7 释放计数必须为 8");
        }
    }

    // ── Q8：释放回调扩容 + 递归 Pump + 泵动中 Drain（rh2-retirement-pump）──
    DeferredRetirementQueue          *g_growth_queue      = nullptr;
    const SubmissionCompletionOracle *g_growth_oracle     = nullptr;
    int                              *g_growth_spare      = nullptr;
    int                               g_growth_left       = 0;
    uint64                            g_growth_serial     = 200;
    int                               g_inner_pump        = -1;
    bool                              g_inner_drain       = true;
    int                               g_inner_drain_count = -1;

    /// 释放回调内部：重入 Pump、尝试 Drain、再入队一条（触发扩容）。
    void GrowingRelease(void *, void *payload)
    {
        ++(*static_cast<int *>(payload));

        g_inner_pump = g_growth_queue->Pump(g_growth_oracle);

        ValueArray<DeferredRetirementQueue::Record> out;
        g_inner_drain       = g_growth_queue->Drain(out);
        g_inner_drain_count = out.GetCount();

        if (g_growth_left > 0)
        {
            --g_growth_left;
            g_growth_queue->Enqueue(g_growth_spare + g_growth_left, nullptr, HitRelease,
                                    MakeToken(g_growth_serial++));
        }
    }

    void TestReleaseCallbackGrowsQueue()
    {
        int hits[8] = {};

        DeferredRetirementQueue queue;
        ScriptedOracle          oracle;
        oracle.complete_through = 1000;

        g_growth_queue      = &queue;
        g_growth_oracle     = &oracle;
        g_growth_spare      = hits + 4;
        g_growth_left       = 4;
        g_growth_serial     = 200;
        g_inner_pump        = -1;
        g_inner_drain       = true;
        g_inner_drain_count = -1;

        for (int i = 0; i < 4; ++i)
            Check(queue.Enqueue(hits + i, nullptr, GrowingRelease, MakeToken(i + 1)),
                  "Q8 前置：初始四条必须入队");

        Check(4 == queue.Pump(&oracle), "Q8 释放回调扩容不得漏项");
        Check(0 == g_inner_pump, "Q8 回调内重入 Pump 必须延后（返回 0）");
        Check(!g_inner_drain, "Q8 泵动中的 Drain 必须被拒");
        Check(0 == g_inner_drain_count, "Q8 被拒的 Drain 不得交出任何记录");
        Check(4u == queue.PendingCount(), "Q8 回调追加的四条必须延后一轮");

        bool initial_once = true, appended_untouched = true;
        for (int i = 0; i < 4; ++i)
        {
            if (hits[i] != 1)
                initial_once = false;
            if (hits[4 + i] != 0)
                appended_untouched = false;
        }
        Check(initial_once, "Q8 首轮四条必须各释放恰好一次");
        Check(appended_untouched, "Q8 回调追加的四条首轮不得被释放");

        Check(4 == queue.Pump(&oracle), "Q8 第二轮必须释放追加的四条");
        Check(0u == queue.PendingCount(), "Q8 两轮后必须清空");

        bool all_once = true;
        for (int i = 0; i < 8; ++i)
            if (hits[i] != 1)
                all_once = false;
        Check(all_once, "Q8 八条载荷必须各销毁恰好一次");
        Check(8ull == queue.GetStats().total_released, "Q8 释放计数必须为 8");

        g_growth_queue  = nullptr;
        g_growth_oracle = nullptr;
    }

    // ── Q9：同址重建不得互相认领票据（rh2-retirement-pump）────────────────
    void TestRebuiltQueueRejectsOldTicket()
    {
        int    payload  = 0;
        uint64 first_id = 0;
        DeferredRetirementQueue::RetirementReservation old_ticket;

        {
            DeferredRetirementQueue first;
            first_id = first.QueueId();

            // 身份是递增序号而不是 this：同址重建才可能被区分开。
            Check(first_id != static_cast<uint64>(reinterpret_cast<uintptr_t>(&first)),
                  "Q9 队列身份不得等于 this（同址重建的唯一区分依据）");
            Check(first.Reserve(old_ticket, 1, 1), "Q9 前置：旧队列必须能预留");
        }// 旧队列在此销毁，票据仍在调用方手里

        DeferredRetirementQueue second;
        Check(second.QueueId() != first_id, "Q9 重建后的队列身份必须不同");
        Check(second.QueueId() != static_cast<uint64>(reinterpret_cast<uintptr_t>(&second)),
              "Q9 新队列身份同样不得等于 this");

        const uint64 foreign_before = second.GetStats().rejected_foreign_queue;
        Check(!second.CommitReservation(old_ticket, 1, 1, &payload, nullptr, HitRelease, MakeToken(1)),
              "Q9 旧队列的票据不得被重建后的队列认领");
        Check(0u == second.PendingCount(), "Q9 拒绝不得入队");
        Check(second.GetStats().rejected_foreign_queue == foreign_before + 1,
              "Q9 必须归因为 foreign_queue");
        Check(old_ticket.IsValid(), "Q9 拒绝不得作废票据");

        DeferredRetirementQueue::RetirementReservation fresh;
        Check(second.Reserve(fresh, 2, 1), "Q9 重建后的队列必须能预留");
        Check(second.CommitReservation(fresh, 2, 1, &payload, nullptr, HitRelease, MakeToken(2)),
              "Q9 重建后的队列必须能提交");

        ScriptedOracle oracle;
        oracle.complete_through = 2;
        Check(1 == second.Pump(&oracle), "Q9 重建后的队列泵动必须释放 1 条");
        Check(1 == payload, "Q9 恰好一次销毁");
    }

    // ── Q10：凭关闭证据 Drain —— 不回调、恰好一次、幂等（rh2-retirement-pump）
    void TestDrainAfterCloseEvidence()
    {
        int hits[4] = {};

        DeferredRetirementQueue queue;
        ScriptedOracle          oracle;
        oracle.complete_through = 2;

        for (int i = 0; i < 4; ++i)
            Check(queue.Enqueue(hits + i, nullptr, HitRelease, MakeToken(i + 1)),
                  "Q10 前置：四条必须入队");

        Check(2 == queue.Pump(&oracle), "Q10 关闭前只放已证明完成的两条");
        Check(hits[0] == 1 && hits[1] == 1, "Q10 已完成的两条必须各释放一次");
        Check(hits[2] == 0 && hits[3] == 0, "Q10 未完成的两条必须原样保留");

        ValueArray<DeferredRetirementQueue::Record> out;
        Check(queue.Drain(out), "Q10 泵动结束后 Drain 必须成功");
        Check(2 == out.GetCount(), "Q10 必须交出剩余两条");
        Check(0u == queue.PendingCount(), "Q10 Drain 后队列必须清空");
        Check(hits[2] == 0 && hits[3] == 0, "Q10 Drain 不得执行释放回调");

        // 关闭点由调用方按自己的销毁顺序统一处置。
        for (int i = 0; i < out.GetCount(); ++i)
            out[i].release(out[i].owner, out[i].payload);
        Check(hits[2] == 1 && hits[3] == 1, "Q10 关闭点处置必须恰好一次");

        ValueArray<DeferredRetirementQueue::Record> again;
        Check(queue.Drain(again), "Q10 二次 Drain 必须仍成功（幂等）");
        Check(0 == again.GetCount(), "Q10 二次 Drain 不得再交出记录");

        oracle.complete_through = 10;
        Check(0 == queue.Pump(&oracle), "Q10 Drain 后泵动不得再释放");

        bool all_once = true;
        for (int i = 0; i < 4; ++i)
            if (hits[i] != 1)
                all_once = false;
        Check(all_once, "Q10 四条合计各销毁恰好一次");
    }

    // ── Q11：合法线程 —— 非法来源拿不到票据，泵动无从销毁（rh2-retirement-pump）
    void TestIllegalThreadCannotReachPump()
    {
        ReleaseContextStore context(4);

        const ReleaseOrigin legal{11, 21, 31};
        Check(context.BindLifetime(legal), "Q11 前置：必须能绑定寿命域");

        ReleaseTicket wrong;
        Check(!context.Reserve(1, wrong, ReleaseOrigin{11, 21, 32}),
              "Q11 非法线程的释放预留必须被拒");
        Check(!wrong.IsValid(), "Q11 被拒不得发出票据");
        Check(1ull == context.GetStats().rejected_wrong_origin, "Q11 必须归因为 wrong_origin");
        Check(0u == context.GetStats().pending, "Q11 被拒不得占用在途名额");

        int hits[2] = {};
        DeferredRetirementQueue queue;
        ScriptedOracle          oracle;
        oracle.complete_through = 100;

        // 没有票据 ⇒ 没有可入队的释放记录 ⇒ 泵动没有任何可销毁的东西。
        Check(0 == queue.Pump(&oracle), "Q11 非法来源不得产生可泵动的记录");
        Check(0u == queue.PendingCount(), "Q11 队列必须为空");
        Check(hits[0] == 0 && hits[1] == 0, "Q11 载荷必须原样存活");

        ReleaseTicket ok;
        Check(context.Reserve(1, ok, legal), "Q11 合法线程必须能预留");
        Check(queue.Enqueue(hits + 1, nullptr, HitRelease, MakeToken(1)),
              "Q11 合法来源必须可入队");
        Check(1 == queue.Pump(&oracle), "Q11 合法来源泵动必须释放 1 条");
        Check(hits[1] == 1 && hits[0] == 0, "Q11 恰好一次且不误伤其他载荷");
    }
}//namespace

// ── Q6：预留/提交/取消的语义（rh2-retire-reserve）───────────────────
void TestReservationContract()
{
    DeferredRetirementQueue queue;

    int dummy = 0;
    auto release = [](void *, void *) {};

    DeferredRetirementQueue::RetirementReservation reservation;

    // 没有预留就提交：必须拒绝，且不产生记录。
    Check(!queue.CommitReservation(reservation, 1, 1, &dummy, nullptr, release, MakeToken(1)),
          "Q6 未预留的提交必须被拒");
    Check(queue.PendingCount() == 0, "Q6 未预留不得入队");

    // 预留后被取消：不得留下记录或占用预留。
    Check(queue.Reserve(reservation, 1, 1), "Q6 首次预留必须成功");
    Check(queue.ReservedCount() == 1, "Q6 预留计数必须为 1");
    Check(queue.CancelReservation(reservation), "Q6 取消必须成功");
    Check(queue.ReservedCount() == 0, "Q6 取消后预留计数必须归零");
    Check(queue.PendingCount() == 0, "Q6 取消不得入队");

    // 一次预留只能提交一次（不可重复使用/误提交给两个资源）。
    Check(queue.Reserve(reservation, 2, 1), "Q6 第二次预留必须成功");
    Check(queue.CommitReservation(reservation, 2, 1, &dummy, nullptr, release, MakeToken(2)),
          "Q6 预留后提交必须成功");
    Check(queue.ReservedCount() == 0, "Q6 提交必须消费预留");
    Check(queue.PendingCount() == 1, "Q6 提交必须入队一条");

    int second = 0;
    Check(!queue.CommitReservation(reservation, 2, 1, &second, nullptr, release, MakeToken(3)),
          "Q6 同一预留不得重复提交");
    Check(queue.PendingCount() == 1, "Q6 重复提交不得入队");

    // 提交要求有效凭据：无效 token 不得被收下。
    Check(queue.Reserve(reservation, 3, 1), "Q6 第三次预留必须成功");
    Check(!queue.CommitReservation(reservation, 3, 1, &second, nullptr, release, GpuSubmissionToken()),
          "Q6 无效凭据的提交必须被拒");
    Check(queue.CancelReservation(reservation), "Q6 被拒后票据必须仍可取消");
    Check(queue.PendingCount() == 1, "Q6 无效提交不得入队");
}

// ── R3 rh3-completion-query：生产判定器只走结构化 query/evidence ──────────
//
// `DeviceQueue` 的构造函数私有（friend VulkanDevice），CPU 台架造不出真队列。
// 这里用 `ISubmissionQuerySource` 适配器接一个**真实** SubmissionTracker：
// 判定链上的每一支都由真实 tracker 产生，而不是由假判定器编造。
//
// 钉住的缺陷：旧实现先比「已证明水位」再查 token。水位是纯序号量，
// 不校验槽位同余/序号范围/记录身份，于是一个伪造的低 serial 或错配 fence 槽位
// 就能被判为 Complete 并触发 GPU 资源释放。现在水位只在结构化查询判定 Invalid
// **之后**、且结构校验仍然成立时才被采信。

namespace
{
    constexpr uint64_t kOracleGen = 7788;
    constexpr uint64_t kRingA     = 9001;
    constexpr uint64_t kRingB     = 9002;

    VkQueue BenchQueue(const uint64_t id)
    {
        return (VkQueue)(size_t)id;
    }

    /// 可控完成探针：all_complete=false 且 complete_through=0 时只能靠 fence 环槽复用证明完成。
    class BenchProbe final : public ISubmissionProbe
    {
    public:

        bool     all_complete     = false;
        uint64_t complete_through = 0;      // 仅证明 serial <= 该值的记录（0 表示都不证明）
        int      calls            = 0;

        SubmissionQueryResult Probe(const SubmissionRecord &record) override
        {
            ++calls;
            return Judge(record);
        }

        SubmissionQueryResult Wait(const SubmissionRecord &record, const uint64_t) override
        {
            ++calls;
            return Judge(record);
        }

    private:

        SubmissionQueryResult Judge(const SubmissionRecord &record) const
        {
            if (all_complete || record.token.submit_serial <= complete_through)
                return SubmissionQueryResult::Complete;

            return SubmissionQueryResult::Pending;
        }
    };

    /// 无设备查询源：四个访问器与 DeviceQueue 的同名方法一一对应。
    class BenchSource final : public ISubmissionQuerySource
    {
    public:

        SubmissionTracker *tracker    = nullptr;
        uint64_t           instance   = kRingA;
        uint64_t           generation = kOracleGen;
        bool               registered = true;

        uint64_t GetInstanceId() const override { return instance; }
        uint64_t GetDeviceGeneration() const override { return generation; }
        bool IsRingRegistered() const override { return registered; }
        SubmissionTracker *GetSubmissionTracker() const override { return tracker; }
    };

    bool BenchSubmit(SubmissionTracker &tracker, const uint64_t ring, GpuSubmissionToken *out)
    {
        uint64_t serial = 0;
        uint32_t slot   = 0;

        out->Reset();

        if (!tracker.ReserveSubmission(ring, &serial, &slot))
            return false;

        return tracker.CommitSubmission(ring, serial, slot, out);
    }
}//namespace

/// CQ-1：合法在飞/完成、伪造凭据、跨队列、代际失配、wrapper 注销。
void TestOracleStructuredVerdicts()
{
    SubmissionTracker tracker(kOracleGen);
    BenchProbe        probe;
    BenchSource       source;

    tracker.SetProbe(&probe);
    source.tracker = &tracker;

    Check(tracker.RegisterRing(kRingA, BenchQueue(1), 8), "CQ-1 注册环 A");
    Check(tracker.RegisterRing(kRingB, BenchQueue(2), 8), "CQ-1 注册环 B");

    const DeviceQueueCompletionOracle oracle(&source);

    GpuSubmissionToken a1, a2, b1;
    Check(BenchSubmit(tracker, kRingA, &a1), "CQ-1 环 A 提交 1");
    Check(BenchSubmit(tracker, kRingA, &a2), "CQ-1 环 A 提交 2");
    Check(BenchSubmit(tracker, kRingB, &b1), "CQ-1 环 B 提交 1");

    // 大环（8 槽）排除槽位复用证明：探针未落定 ⇒ 只能 Pending。
    Check(SubmissionCompletion::Pending == oracle.Query(a1), "CQ-1 合法在飞提交必须 Pending");
    Check(SubmissionCompletion::Pending == oracle.Query(a2), "CQ-1 第二条在飞提交必须 Pending");

    probe.all_complete = true;
    Check(tracker.ResolveSubmittedRecords() == 3u, "CQ-1 三条记录都应被探针解析");
    Check(SubmissionCompletion::Complete == oracle.Query(a1), "CQ-1 探针证明完成必须 Complete");
    Check(SubmissionCompletion::Complete == oracle.Query(a2), "CQ-1 第二条证明完成必须 Complete");
    probe.all_complete = false;

    // 水位已覆盖 serial 1：旧实现会在这里放行下面两条伪造凭据。
    Check(tracker.GetProvenCompletedSerial(kRingA) == 2ull, "CQ-1 水位应推进到 2");

    GpuSubmissionToken forged_low = a1;
    forged_low.submit_serial = 1;
    forged_low.fence_index   = 7;         // (1-1)%8 == 0，7 是错配
    Check(!tracker.ValidateTokenStructure(forged_low), "CQ-1 伪造低序号的结构校验必须失败");
    Check(SubmissionCompletion::Unknown == oracle.Query(forged_low),
          "CQ-1 伪造低 serial/错配槽位不得被水位放行");

    GpuSubmissionToken forged_slot = a2;
    forged_slot.fence_index = 0;          // (2-1)%8 == 1，0 是错配
    Check(SubmissionCompletion::Unknown == oracle.Query(forged_slot),
          "CQ-1 真实序号配错槽位必须 Unknown");

    // 序号越界：槽位同余故意做对，排除「只是同余不符」的干扰。
    GpuSubmissionToken beyond = a1;
    beyond.submit_serial = 99;
    beyond.fence_index   = static_cast<uint32_t>((99 - 1) % 8);
    Check(SubmissionCompletion::Unknown == oracle.Query(beyond),
          "CQ-1 超出提交总数的序号必须 Unknown");

    Check(SubmissionCompletion::Unknown == oracle.Query(b1),
          "CQ-1 跨队列凭据必须 Unknown（不得跨环比序号）");

    GpuSubmissionToken old_gen = a1;
    old_gen.device_generation = kOracleGen + 1;
    Check(SubmissionCompletion::Unknown == oracle.Query(old_gen),
          "CQ-1 设备代际失配必须 Unknown");

    Check(SubmissionCompletion::Unknown == oracle.Query(GpuSubmissionToken()),
          "CQ-1 空凭据必须 Unknown");

    SubmissionTracker *saved = source.tracker;
    source.tracker = nullptr;
    Check(SubmissionCompletion::Unknown == oracle.Query(a1), "CQ-1 无 tracker 必须 Unknown");
    source.tracker = saved;

    // wrapper 注销：环对象与记录仍保活（tracker 侧仍可判定），判定器必须停下来。
    Check(tracker.UnregisterRing(kRingA), "CQ-1 注销环 A");
    Check(tracker.HasRing(kRingA), "CQ-1 注销后环对象必须仍保活");
    Check(!tracker.IsRingRegistered(kRingA), "CQ-1 注销后环不得仍在册");
    Check(SubmissionCompletion::Unknown == oracle.Query(a1),
          "CQ-1 环已不在册时不得声称完成（即使记录仍可判定）");

    source.registered = false;
    Check(SubmissionCompletion::Unknown == oracle.Query(a1),
          "CQ-1 wrapper 注销后必须 Unknown");
}

/// CQ-2：记录被回收后，已证明水位仍是唯一能放行真实凭据的证据。
void TestOracleRecycledRecordUsesProvenWatermark()
{
    SubmissionTracker tracker(kOracleGen, 2u);   // 每环最多 2 条 ⇒ 第三次提交必然回收队首
    BenchProbe        probe;
    BenchSource       source;

    tracker.SetProbe(&probe);
    source.tracker = &tracker;

    Check(tracker.RegisterRing(kRingA, BenchQueue(1), 8), "CQ-2 注册环");

    const DeviceQueueCompletionOracle oracle(&source);

    GpuSubmissionToken t1, t2, t3;
    Check(BenchSubmit(tracker, kRingA, &t1), "CQ-2 提交 1");
    Check(BenchSubmit(tracker, kRingA, &t2), "CQ-2 提交 2");

    Check(SubmissionCompletion::Pending == oracle.Query(t1), "CQ-2 未证明的队首必须 Pending");

    probe.all_complete = true;
    Check(tracker.ResolveSubmittedRecords() == 2u, "CQ-2 两条记录都应被证明");
    Check(tracker.GetProvenCompletedSerial(kRingA) == 2ull, "CQ-2 水位应推进到 2");
    probe.all_complete = false;

    Check(SubmissionCompletion::Complete == oracle.Query(t1), "CQ-2 证明后队首必须 Complete");

    Check(BenchSubmit(tracker, kRingA, &t3), "CQ-2 队首证明后必须能继续提交");
    Check(tracker.QueryToken(t1) == SubmissionQueryResult::Invalid, "CQ-2 已回收记录必须 Invalid");
    Check(tracker.ValidateTokenStructure(t1), "CQ-2 已回收的真实凭据结构仍成立");

    // 只用 QueryToken 会让这条真实完成的提交永远留在退役队列里（永不回收缺陷）。
    Check(SubmissionCompletion::Complete == oracle.Query(t1),
          "CQ-2 已回收但水位已证明的凭据必须 Complete");

    GpuSubmissionToken forged = t1;
    forged.fence_index = 5;
    Check(!tracker.ValidateTokenStructure(forged), "CQ-2 伪造槽位结构校验必须失败");
    Check(SubmissionCompletion::Unknown == oracle.Query(forged),
          "CQ-2 已回收水位不得为伪造槽位背书");
}

/// CQ-3：记录已回收但水位尚未覆盖 ⇒ 保守保留，绝不猜完成。
void TestOracleRecycledWithoutProofKeeps()
{
    SubmissionTracker tracker(kOracleGen, 2u);
    BenchProbe        probe;
    BenchSource       source;

    // 只证明 serial 1：队首可回收，但新队首 serial 2 仍未证明
    // ⇒ 连续前缀在新队首处截断 ⇒ 水位回落到 0，覆盖不到已回收的 serial 1。
    probe.complete_through = 1;
    tracker.SetProbe(&probe);
    source.tracker = &tracker;

    Check(tracker.RegisterRing(kRingA, BenchQueue(1), 8), "CQ-3 注册环");

    const DeviceQueueCompletionOracle oracle(&source);

    GpuSubmissionToken t1, t2, t3;
    Check(BenchSubmit(tracker, kRingA, &t1), "CQ-3 提交 1");
    Check(BenchSubmit(tracker, kRingA, &t2), "CQ-3 提交 2");

    Check(tracker.ResolveSubmittedRecords() == 1u, "CQ-3 只有 serial 1 应被证明");
    Check(tracker.GetProvenCompletedSerial(kRingA) == 1ull, "CQ-3 水位应停在已证明前缀 serial 1");

    Check(BenchSubmit(tracker, kRingA, &t3), "CQ-3 第三次提交应回收队首");
    Check(tracker.QueryToken(t1) == SubmissionQueryResult::Invalid, "CQ-3 队首应已被回收");
    Check(tracker.ValidateTokenStructure(t1), "CQ-3 真实凭据结构仍成立");
    Check(tracker.GetProvenCompletedSerial(kRingA) == 0ull,
          "CQ-3 新队首未证明时水位必须回落为 0");

    Check(SubmissionCompletion::Unknown == oracle.Query(t1),
          "CQ-3 水位未覆盖的已回收凭据必须 Unknown（保留，不得释放）");
}

/// CQ-4：设备丢失与被放弃记录都不得给出完成结论，且不波及其它环。
void TestOracleDeviceLostAndAbandoned()
{
    SubmissionTracker tracker(kOracleGen);
    BenchProbe        probe;
    BenchSource       source;

    tracker.SetProbe(&probe);
    source.tracker = &tracker;

    Check(tracker.RegisterRing(kRingA, BenchQueue(1), 8), "CQ-4 注册环 A");
    Check(tracker.RegisterRing(kRingB, BenchQueue(2), 8), "CQ-4 注册环 B");

    const DeviceQueueCompletionOracle oracle(&source);

    GpuSubmissionToken a1, b1;
    Check(BenchSubmit(tracker, kRingA, &a1), "CQ-4 提交 A1");
    Check(BenchSubmit(tracker, kRingB, &b1), "CQ-4 提交 B1");

    probe.all_complete = true;
    Check(tracker.ResolveSubmittedRecords() == 2u, "CQ-4 两条记录都应被证明");
    probe.all_complete = false;

    Check(SubmissionCompletion::Complete == oracle.Query(a1), "CQ-4 丢失前 A1 必须 Complete");

    tracker.MarkDeviceLost(kRingA);

    Check(SubmissionCompletion::Unknown == oracle.Query(a1),
          "CQ-4 设备丢失后必须 Unknown（不得凭旧证明释放）");
    Check(tracker.GetProvenCompletedSerial(kRingA) == 0ull, "CQ-4 丢失环水位必须归零");

    BenchSource source_b;
    source_b.tracker  = &tracker;
    source_b.instance = kRingB;

    const DeviceQueueCompletionOracle oracle_b(&source_b);
    Check(SubmissionCompletion::Complete == oracle_b.Query(b1),
          "CQ-4 丢失判定不得波及其它环");

    // 预留后放弃 ⇒ 记录进入 Abandoned 终态。放弃不推进 submit_count，
    // 故该 serial 从未提交过 ⇒ 结构校验先行拒绝（Invalid），同样不得当作完成。
    uint64_t serial = 0;
    uint32_t slot   = 0;
    Check(tracker.ReserveSubmission(kRingB, &serial, &slot), "CQ-4 必须能预留");
    tracker.AbandonSubmission(kRingB, serial, slot);

    Check(tracker.AuditRecords().abandoned == 1u, "CQ-4 预留应被改判为 Abandoned 终态");

    GpuSubmissionToken abandoned;
    abandoned.queue_instance    = kRingB;
    abandoned.device_generation = kOracleGen;
    abandoned.submit_serial     = serial;
    abandoned.fence_index       = slot;
    abandoned.submitted         = 1;

    Check(tracker.QueryToken(abandoned) == SubmissionQueryResult::Invalid,
          "CQ-4 从未提交的放弃序号必须被结构校验拒绝");
    Check(SubmissionCompletion::Unknown == oracle_b.Query(abandoned),
          "CQ-4 被放弃的记录必须 Unknown（不得当作完成）");
}

/// CQ-5：端到端 —— 泵动只释放合法 Complete，伪造/跨队列/旧代际一律保留。
void TestOracleOnlyLegitimateCompleteReleases()
{
    ResetReleaseProbe();

    SubmissionTracker tracker(kOracleGen);
    BenchProbe        probe;
    BenchSource       source;

    tracker.SetProbe(&probe);
    source.tracker = &tracker;

    Check(tracker.RegisterRing(kRingA, BenchQueue(1), 8), "CQ-5 注册环 A");
    Check(tracker.RegisterRing(kRingB, BenchQueue(2), 8), "CQ-5 注册环 B");

    const DeviceQueueCompletionOracle oracle(&source);

    GpuSubmissionToken good, cross_queue;
    Check(BenchSubmit(tracker, kRingA, &good), "CQ-5 合法提交");
    Check(BenchSubmit(tracker, kRingB, &cross_queue), "CQ-5 跨队列提交");

    GpuSubmissionToken forged_slot = good;
    forged_slot.fence_index = 3;

    GpuSubmissionToken forged_low = good;
    forged_low.submit_serial = 1;
    forged_low.fence_index   = 6;

    GpuSubmissionToken old_gen = good;
    old_gen.device_generation = kOracleGen + 1;

    // 水位推进到覆盖 serial 1：这正是旧实现放行全部伪造凭据的条件。
    probe.all_complete = true;
    tracker.ResolveSubmittedRecords();
    probe.all_complete = false;
    Check(tracker.GetProvenCompletedSerial(kRingA) == 1ull, "CQ-5 水位应覆盖 serial 1");

    DeferredRetirementQueue queue;
    int payload[5] = {};
    int owner      = 0;

    Check(queue.Enqueue(payload + 0, &owner, CountingRelease, good,        "cq-good"),        "CQ-5 合法凭据入队");
    Check(queue.Enqueue(payload + 1, &owner, CountingRelease, forged_slot, "cq-forged-slot"), "CQ-5 伪造槽位入队");
    Check(queue.Enqueue(payload + 2, &owner, CountingRelease, forged_low,  "cq-forged-low"),  "CQ-5 伪造低序号入队");
    Check(queue.Enqueue(payload + 3, &owner, CountingRelease, cross_queue, "cq-cross-queue"), "CQ-5 跨队列凭据入队");
    Check(queue.Enqueue(payload + 4, &owner, CountingRelease, old_gen,     "cq-old-gen"),     "CQ-5 旧代际凭据入队");

    const uint64 unknown_before = queue.GetStats().unknown_kept;

    Check(1 == queue.Pump(&oracle), "CQ-5 只有合法 Complete 允许释放（恰好 1 条）");
    Check(1 == g_released_count, "CQ-5 伪造/跨队列/旧代际凭据不得触发释放");
    Check(4u == queue.PendingCount(), "CQ-5 其余四条必须保留");
    Check(queue.GetStats().unknown_kept == unknown_before + 4,
          "CQ-5 四条不可判定必须逐条计入 unknown_kept");

    Check(0 == queue.Pump(&oracle), "CQ-5 第二次泵动不得释放任何条目");
    Check(1 == g_released_count, "CQ-5 释放必须恰好一次");
    Check(4u == queue.PendingCount(), "CQ-5 保留条目不得丢失");
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestDeferredRetirementQueue"));

    TestEnqueueRejections();
    TestOnlyCompleteReleases();
    TestNullOracleKeepsEverything();
    TestDrainHandsOffEverything();
    TestPumpDoesNotSkipSwappedRecords();
    TestDeviceOracleWithoutQueueIsUnknown();
    TestReservationContract();
    TestQueryCallbackGrowsQueue();
    TestReleaseCallbackGrowsQueue();
    TestRebuiltQueueRejectsOldTicket();
    TestDrainAfterCloseEvidence();
    TestIllegalThreadCannotReachPump();
    TestOracleStructuredVerdicts();
    TestOracleRecycledRecordUsesProvenWatermark();
    TestOracleRecycledWithoutProofKeeps();
    TestOracleDeviceLostAndAbandoned();
    TestOracleOnlyLegitimateCompleteReleases();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestDeferredRetirementQueue: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestDeferredRetirementQueue: %d 项全部通过 ===", g_passed);
    return 0;
}
