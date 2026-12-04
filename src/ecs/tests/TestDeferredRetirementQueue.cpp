// TestDeferredRetirementQueue.cpp —— P3-1：延迟退役队列的三态纪律（纯 CPU）
//
// 本测试的全部意义是钉住一条纪律：**只有 Complete 允许释放**。
//   Pending  → 保留（还没到水位）
//   Unknown  → 保留并计数（无法判定，绝不猜）
//   无 token → 拒绝入队（永远无法证明完成，收下等于假装能证明）
//
// 用假判定器把三种状态独立驱动，不需要设备。生产判定器
// `DeviceQueueCompletionOracle` 的映射由真实设备用例另行覆盖。
//
// 运行：`TestDeferredRetirementQueue`，退出码 0 = 全部通过。

#include <hgl/vk/DeferredRetirementQueue.h>
#include <hgl/vk/DeviceQueueCompletionOracle.h>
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

    if (g_failed != 0)
    {
        GLogError(u8"=== TestDeferredRetirementQueue: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestDeferredRetirementQueue: %d 项全部通过 ===", g_passed);
    return 0;
}
