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
// 再往后是 R3 `rh3-multi-queue`：`MultiQueueCompletionOracle` 把同一套判定按
// 真实 wrapper 身份路由到 graphics/compute/upload 与同物理队列的多个 wrapper。
//
// 运行：`TestDeferredRetirementQueue`，退出码 0 = 全部通过。

#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/DeviceQueueCompletionOracle.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/core/ResourceReleaseContext.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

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
// `Queue` 的构造函数私有（friend Device），CPU 台架造不出真队列。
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

    /// 无设备查询源：四个访问器与 Queue 的同名方法一一对应。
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

// ── R3 rh3-multi-queue：多物理队列 / 同物理队列多 wrapper 的证据收敛 ──────
//
// 钉住的缺陷：`DeviceQueueCompletionOracle` 只绑定一个来源，对别的队列发出的
// token 一律 Unknown。一个退役队列被 graphics/compute/upload 共用时
// （`ResourceRetirementRing::Pump` 就是多环共享一个退役队列），只喂单队列判定器
// 会让其余队列的记录永远停在 Unknown —— 既不释放也不报错，静默泄漏。
//
// 下面全部用**真实** SubmissionTracker：身份、序号域、同步域、水位、结构校验
// 都由生产实现产生，台架只提供可控的 fence 探针。

namespace
{
    constexpr uint64_t kMqGraphics = 9101;
    constexpr uint64_t kMqCompute  = 9102;
    constexpr uint64_t kMqUpload   = 9103;

    /// 按「队列身份 + 序号」判定的探针：共享 tracker 上必须能只证明一条队列，
    /// 否则三条环的首次提交都是 serial=1，会被一视同仁地放行。
    class BenchMultiProbe final : public ISubmissionProbe
    {
    public:

        uint64_t complete_queue   = 0;    // 0 = 一条都不证明
        uint64_t complete_through = 0;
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
            if (complete_queue != 0
                && record.token.queue_instance == complete_queue
                && record.token.submit_serial <= complete_through)
                return SubmissionQueryResult::Complete;

            return SubmissionQueryResult::Pending;
        }
    };

    /// 登记三条独立环 + 三个查询源 + 一个多队列判定器。
    struct MqBench
    {
        SubmissionTracker tracker{kOracleGen};
        BenchMultiProbe   probe;
        BenchSource       graphics;
        BenchSource       compute;
        BenchSource       upload;
        MultiQueueCompletionOracle oracle;

        MqBench()
        {
            tracker.SetProbe(&probe);

            graphics.tracker = &tracker;
            compute.tracker  = &tracker;
            upload.tracker   = &tracker;

            graphics.instance = kMqGraphics;
            compute.instance  = kMqCompute;
            upload.instance   = kMqUpload;
        }

        bool RegisterAll()
        {
            return tracker.RegisterRing(kMqGraphics, BenchQueue(11), 8)
                && tracker.RegisterRing(kMqCompute,  BenchQueue(12), 8)
                && tracker.RegisterRing(kMqUpload,   BenchQueue(13), 8)
                && oracle.Add(&graphics)
                && oracle.Add(&compute)
                && oracle.Add(&upload);
        }
    };
}//namespace

/// MQ-1：graphics/compute/upload 各自 Pending→Complete；三条环首次提交序号都是 1，
///        完成一条绝不能替另外两条背书（不跨队列比较 serial）。
void TestMultiQueuePerIdentityConvergence()
{
    ResetReleaseProbe();

    MqBench bench;
    Check(bench.RegisterAll(), "MQ-1 注册三条环并登记三个来源");
    Check(bench.oracle.GetCount() == 3u, "MQ-1 判定器持有三个来源");
    Check(bench.oracle.Contains(kMqGraphics) && bench.oracle.Contains(kMqCompute)
              && bench.oracle.Contains(kMqUpload), "MQ-1 三个身份都在册");

    GpuSubmissionToken tg, tc, tu;
    Check(BenchSubmit(bench.tracker, kMqGraphics, &tg), "MQ-1 graphics 提交");
    Check(BenchSubmit(bench.tracker, kMqCompute,  &tc), "MQ-1 compute 提交");
    Check(BenchSubmit(bench.tracker, kMqUpload,   &tu), "MQ-1 upload 提交");

    Check(tg.submit_serial == 1ull && tc.submit_serial == 1ull && tu.submit_serial == 1ull,
          "MQ-1 三条队列首次提交序号相同（跨队列序号不可比的构造前提）");
    Check(tg.queue_instance != tc.queue_instance && tc.queue_instance != tu.queue_instance,
          "MQ-1 三条队列身份互不相同");

    DeferredRetirementQueue queue;
    int payload[3] = {};
    int owner      = 0;

    Check(queue.Enqueue(payload + 0, &owner, CountingRelease, tg, "mq-graphics"), "MQ-1 graphics 入队");
    Check(queue.Enqueue(payload + 1, &owner, CountingRelease, tc, "mq-compute"),  "MQ-1 compute 入队");
    Check(queue.Enqueue(payload + 2, &owner, CountingRelease, tu, "mq-upload"),   "MQ-1 upload 入队");

    Check(0 == queue.Pump(&bench.oracle), "MQ-1 三条都在飞时一条都不许释放");
    Check(3u == queue.PendingCount(), "MQ-1 三条都保留");
    Check(0 == g_released_count, "MQ-1 在飞期间不得调用释放回调");

    // 只证明 graphics：compute/upload 的 serial 同样是 1，绝不能被顺带放行。
    bench.probe.complete_queue   = kMqGraphics;
    bench.probe.complete_through = 1;

    Check(1 == queue.Pump(&bench.oracle), "MQ-1 graphics 完成后只释放它自己那一条");
    Check(1 == g_released_count, "MQ-1 释放计数为 1");
    Check(g_last_payload == payload + 0, "MQ-1 释放的必须是 graphics 的载荷");
    Check(2u == queue.PendingCount(), "MQ-1 compute/upload 仍在飞");
    Check(bench.tracker.GetProvenCompletedSerial(kMqGraphics) == 1ull, "MQ-1 graphics 水位推进");
    Check(bench.tracker.GetProvenCompletedSerial(kMqCompute) == 0ull, "MQ-1 compute 水位不得被带推进");
    Check(bench.tracker.GetProvenCompletedSerial(kMqUpload) == 0ull, "MQ-1 upload 水位不得被带推进");

    bench.probe.complete_queue = kMqCompute;
    Check(1 == queue.Pump(&bench.oracle), "MQ-1 compute 完成后只释放它自己那一条");
    Check(2 == g_released_count, "MQ-1 累计释放 2 条");
    Check(g_last_payload == payload + 1, "MQ-1 第二次释放的必须是 compute 的载荷");
    Check(1u == queue.PendingCount(), "MQ-1 upload 仍在飞");

    bench.probe.complete_queue = kMqUpload;
    Check(1 == queue.Pump(&bench.oracle), "MQ-1 upload 完成后释放最后一条");
    Check(3 == g_released_count, "MQ-1 三条各释放恰好一次");
    Check(g_last_payload == payload + 2, "MQ-1 第三次释放的必须是 upload 的载荷");
    Check(0u == queue.PendingCount(), "MQ-1 队列清空");
    Check(0 == queue.Pump(&bench.oracle), "MQ-1 清空后再泵动不得重复释放");
    Check(3 == g_released_count, "MQ-1 不得重复释放");
}

/// MQ-2：同一物理 VkQueue 上的两个 wrapper 仍按真实身份判断；
///        并钉住「单队列判定器喂共享退役队列 ⇒ 另一条永久 Unknown」这个缺陷。
void TestMultiQueueSamePhysicalQueueWrappers()
{
    ResetReleaseProbe();

    SubmissionTracker tracker(kOracleGen);
    BenchMultiProbe   probe;
    tracker.SetProbe(&probe);

    constexpr uint64_t kWrapperX = 9111;
    constexpr uint64_t kWrapperY = 9112;
    const VkQueue      physical  = BenchQueue(21);

    Check(tracker.RegisterRing(kWrapperX, physical, 8), "MQ-2 注册 wrapper X");
    Check(tracker.RegisterRing(kWrapperY, physical, 8), "MQ-2 同物理队列注册 wrapper Y");

    Mutex *domain_x = tracker.GetQueueSyncMutex(physical);
    Mutex *domain_y = tracker.GetQueueSyncMutex(physical);
    Check(domain_x != nullptr, "MQ-2 同步域锁存在");
    Check(domain_x == domain_y, "MQ-2 两个 wrapper 共用同一把物理队列同步域锁");
    Check(tracker.GetDomainCount() == 1u, "MQ-2 同物理队列归并到同一个同步域");

    BenchSource x, y;
    x.tracker = &tracker;
    y.tracker = &tracker;
    x.instance = kWrapperX;
    y.instance = kWrapperY;

    Check(kWrapperX != kWrapperY, "MQ-2 两个 wrapper 身份不同（身份是 wrapper 不是 VkQueue）");

    GpuSubmissionToken tx, ty;
    Check(BenchSubmit(tracker, kWrapperX, &tx), "MQ-2 wrapper X 提交");
    Check(BenchSubmit(tracker, kWrapperY, &ty), "MQ-2 wrapper Y 提交");
    Check(tx.submit_serial == 1ull && ty.submit_serial == 1ull,
          "MQ-2 同物理队列两个 wrapper 各有独立序号域（都是 serial=1）");

    DeferredRetirementQueue queue;
    int payload[2] = {};
    int owner      = 0;
    Check(queue.Enqueue(payload + 0, &owner, CountingRelease, tx, "mq-x"), "MQ-2 X 入队");
    Check(queue.Enqueue(payload + 1, &owner, CountingRelease, ty, "mq-y"), "MQ-2 Y 入队");

    probe.complete_queue   = kWrapperX;
    probe.complete_through = 1;

    // 缺陷复现：只绑定 X 的单队列判定器，对 Y 的 token 一律 Unknown。
    {
        const DeviceQueueCompletionOracle single(&x);
        Check(single.Query(tx) == SubmissionCompletion::Complete, "MQ-2 单队列判定器认得 X");
        Check(single.Query(ty) == SubmissionCompletion::Unknown,
              "MQ-2 单队列判定器对同物理队列的另一个 wrapper 判 Unknown（缺陷前提）");

        const uint64 unknown_before = queue.GetStats().unknown_kept;
        Check(1 == queue.Pump(&single), "MQ-2 单队列判定器只能释放 X");
        Check(1u == queue.PendingCount(), "MQ-2 Y 被永久保留");
        Check(queue.GetStats().unknown_kept == unknown_before + 1,
              "MQ-2 Y 每轮都计入 unknown_kept（静默泄漏的可观测信号）");
        Check(0 == queue.Pump(&single), "MQ-2 再泵动也放不出 Y");
        Check(1u == queue.PendingCount(), "MQ-2 Y 仍然保留");
    }

    // 修复：多队列判定器按真实身份路由，两个 wrapper 都能收敛。
    MultiQueueCompletionOracle oracle;
    Check(oracle.Add(&x), "MQ-2 登记 wrapper X");
    Check(oracle.Add(&y), "MQ-2 同物理队列的 wrapper Y 也能登记（去重按身份不按句柄）");
    Check(oracle.GetCount() == 2u, "MQ-2 两个来源");

    probe.complete_queue = kWrapperY;      // Y 自己的 fence 随后完成
    Check(1 == queue.Pump(&oracle), "MQ-2 多队列判定器释放 Y");
    Check(2 == g_released_count, "MQ-2 两条各释放恰好一次");
    Check(g_last_payload == payload + 1, "MQ-2 释放的是 Y 的载荷");
    Check(0u == queue.PendingCount(), "MQ-2 队列清空");
    Check(tracker.GetProvenCompletedSerial(kWrapperY) == 1ull, "MQ-2 Y 自己的水位推进");
}

/// MQ-3：登记纪律与 fail-closed —— 空指针/零身份/重复/超容量/未登记身份。
void TestMultiQueueRegistrationDiscipline()
{
    ResetReleaseProbe();

    MultiQueueCompletionOracle oracle;
    Check(oracle.GetCount() == 0u, "MQ-3 初始为空");

    GpuSubmissionToken token = MakeToken(1);
    token.queue_instance    = kMqGraphics;
    token.device_generation = kOracleGen;
    Check(oracle.Query(token) == SubmissionCompletion::Unknown, "MQ-3 空判定器一律 Unknown");

    Check(!oracle.Add(nullptr), "MQ-3 空指针登记被拒");

    BenchSource zero;
    zero.instance = 0;
    Check(!oracle.Add(&zero), "MQ-3 零身份登记被拒（不可能是有效 token 的队列）");
    Check(oracle.GetCount() == 0u, "MQ-3 被拒的登记不改状态");

    BenchSource srcs[kCompletionOracleMaxQueues + 1];
    for (uint32_t i = 0; i < kCompletionOracleMaxQueues + 1; ++i)
        srcs[i].instance = 9201ull + i;

    for (uint32_t i = 0; i < kCompletionOracleMaxQueues; ++i)
        Check(oracle.Add(&srcs[i]), "MQ-3 容量内登记成功");

    Check(oracle.GetCount() == kCompletionOracleMaxQueues, "MQ-3 容量打满");
    Check(!oracle.Add(&srcs[kCompletionOracleMaxQueues]), "MQ-3 超容量登记被拒");
    Check(oracle.GetCount() == kCompletionOracleMaxQueues, "MQ-3 超容量不改状态");
    Check(!oracle.Add(&srcs[0]), "MQ-3 重复身份登记被拒");
    Check(oracle.GetCount() == kCompletionOracleMaxQueues, "MQ-3 重复登记不改状态");

    Check(oracle.Contains(9201ull), "MQ-3 已登记身份可查");
    Check(!oracle.Contains(9199ull), "MQ-3 未登记身份查不到");
    Check(!oracle.Contains(0), "MQ-3 零身份查不到");
    Check(oracle.GetSource(0) == &srcs[0], "MQ-3 按登记顺序取来源");
    Check(oracle.GetSource(kCompletionOracleMaxQueues) == nullptr, "MQ-3 越界取来源返回空");

    GpuSubmissionToken unregistered = token;
    unregistered.queue_instance = 9199ull;
    Check(oracle.Query(unregistered) == SubmissionCompletion::Unknown,
          "MQ-3 未登记身份的 token 一律 Unknown（不得猜完成）");

    Check(!oracle.Remove(nullptr), "MQ-3 空指针注销被拒");
    Check(!oracle.Remove(&zero), "MQ-3 未登记的来源注销被拒");
    Check(oracle.Remove(&srcs[0]), "MQ-3 注销已登记来源");
    Check(oracle.GetCount() == kCompletionOracleMaxQueues - 1, "MQ-3 注销后计数减一");
    Check(!oracle.Contains(9201ull), "MQ-3 注销后身份不再在册");
    Check(oracle.GetSource(0) == &srcs[1], "MQ-3 注销后其余来源前移（不留空洞）");

    GpuSubmissionToken removed = token;
    removed.queue_instance = 9201ull;
    Check(oracle.Query(removed) == SubmissionCompletion::Unknown, "MQ-3 注销后该队列 token 转 Unknown");

    Check(oracle.Add(&srcs[0]), "MQ-3 注销后可重新登记");
    Check(oracle.Contains(9201ull), "MQ-3 重新登记后身份回到在册");

    GpuSubmissionToken invalid;
    Check(oracle.Query(invalid) == SubmissionCompletion::Unknown, "MQ-3 无效 token 一律 Unknown");
}

/// MQ-4：多队列层不放宽任何单队列闸门 —— wrapper 注销 / 设备丢失 / 旧代际。
void TestMultiQueueDoesNotWeakenSingleQueueGates()
{
    ResetReleaseProbe();

    MqBench bench;
    Check(bench.RegisterAll(), "MQ-4 注册三条环并登记三个来源");

    GpuSubmissionToken tg, tc, tu;
    Check(BenchSubmit(bench.tracker, kMqGraphics, &tg), "MQ-4 graphics 提交");
    Check(BenchSubmit(bench.tracker, kMqCompute,  &tc), "MQ-4 compute 提交");
    Check(BenchSubmit(bench.tracker, kMqUpload,   &tu), "MQ-4 upload 提交");

    DeferredRetirementQueue queue;
    int payload[3] = {};
    int owner      = 0;
    Check(queue.Enqueue(payload + 0, &owner, CountingRelease, tg, "mq4-g"), "MQ-4 graphics 入队");
    Check(queue.Enqueue(payload + 1, &owner, CountingRelease, tc, "mq4-c"), "MQ-4 compute 入队");
    Check(queue.Enqueue(payload + 2, &owner, CountingRelease, tu, "mq4-u"), "MQ-4 upload 入队");

    // upload 的 wrapper 注销：来源仍在判定器里，但在册标志为假 ⇒ 必须 Unknown。
    bench.upload.registered = false;
    bench.probe.complete_queue   = kMqUpload;
    bench.probe.complete_through = 1;
    Check(bench.oracle.Query(tu) == SubmissionCompletion::Unknown,
          "MQ-4 wrapper 已注销 ⇒ Unknown（多队列层不得绕过在册闸门）");
    Check(0 == queue.Pump(&bench.oracle), "MQ-4 注销的队列不得释放");
    Check(3u == queue.PendingCount(), "MQ-4 三条都保留");
    bench.upload.registered = true;

    // 只证明 graphics，然后让 compute 设备丢失：graphics 仍 Complete，compute 转 Unknown。
    bench.probe.complete_queue   = kMqGraphics;
    bench.probe.complete_through = 1;
    Check(1 == queue.Pump(&bench.oracle), "MQ-4 graphics 完成释放一条");
    Check(2u == queue.PendingCount(), "MQ-4 compute/upload 保留");

    bench.tracker.MarkDeviceLost(kMqCompute);
    Check(bench.oracle.Query(tc) == SubmissionCompletion::Unknown,
          "MQ-4 设备丢失的环 ⇒ Unknown（不得当作完成）");
    Check(bench.oracle.Query(tg) == SubmissionCompletion::Complete,
          "MQ-4 一条队列设备丢失不得牵连其他队列的完成判定");
    Check(bench.tracker.GetProvenCompletedSerial(kMqCompute) == 0ull,
          "MQ-4 设备丢失的环水位归零");
    Check(bench.tracker.GetProvenCompletedSerial(kMqUpload) == 0ull,
          "MQ-4 设备丢失不得牵连其他队列的水位");

    // upload 正常证明 ⇒ 仍能释放；compute 永久保留。
    bench.probe.complete_queue   = kMqUpload;
    bench.probe.complete_through = 1;
    Check(1 == queue.Pump(&bench.oracle), "MQ-4 upload 完成释放一条（不受 compute 丢失牵连）");
    Check(2 == g_released_count, "MQ-4 累计释放 2 条");
    Check(1u == queue.PendingCount(), "MQ-4 设备丢失的那条永久保留");
    Check(0 == queue.Pump(&bench.oracle), "MQ-4 再泵动不得释放设备丢失的记录");

    // 旧代际：身份在册也一律 Unknown。
    GpuSubmissionToken old_gen = tu;
    old_gen.device_generation = kOracleGen + 1;
    Check(bench.oracle.Query(old_gen) == SubmissionCompletion::Unknown,
          "MQ-4 旧设备代际 ⇒ Unknown");

    // 注销来源后，该队列的 token 立刻失去证据集合归属。
    Check(bench.oracle.Remove(&bench.upload), "MQ-4 注销 upload 来源");
    Check(bench.oracle.Query(tu) == SubmissionCompletion::Unknown,
          "MQ-4 来源被注销后 token 转 Unknown");
    Check(bench.oracle.GetCount() == 2u, "MQ-4 判定器剩两个来源");
}

/// MQ-5：端到端 —— 共享退役队列里合法/伪造/未登记/旧代际混排，只释放合法 Complete。
void TestMultiQueueOnlyLegitimateCompleteReleases()
{
    ResetReleaseProbe();

    MqBench bench;
    Check(bench.RegisterAll(), "MQ-5 注册三条环并登记三个来源");

    GpuSubmissionToken g1, g2, c1;
    Check(BenchSubmit(bench.tracker, kMqGraphics, &g1), "MQ-5 graphics 首次提交");
    Check(BenchSubmit(bench.tracker, kMqGraphics, &g2), "MQ-5 graphics 二次提交");
    Check(BenchSubmit(bench.tracker, kMqCompute,  &c1), "MQ-5 compute 提交");

    // 水位推进到覆盖 graphics 的 serial 1/2：这正是裸水位实现放行伪造凭据的条件。
    bench.probe.complete_queue   = kMqGraphics;
    bench.probe.complete_through = 2;
    bench.tracker.ResolveSubmittedRecords();
    Check(bench.tracker.GetProvenCompletedSerial(kMqGraphics) == 2ull, "MQ-5 graphics 水位覆盖 2");
    Check(bench.tracker.GetProvenCompletedSerial(kMqCompute) == 0ull, "MQ-5 compute 水位仍为 0");

    GpuSubmissionToken forged_slot = g1;
    forged_slot.fence_index = 5;                 // (1-1)%8 == 0，槽位同余不成立

    GpuSubmissionToken unregistered = g1;
    unregistered.queue_instance = 9199ull;       // 结构合法但身份不在证据集合里

    GpuSubmissionToken old_gen = c1;
    old_gen.device_generation = kOracleGen + 1;

    DeferredRetirementQueue queue;
    int payload[5] = {};
    int owner      = 0;

    Check(queue.Enqueue(payload + 0, &owner, CountingRelease, g1,           "mq5-g1"),     "MQ-5 graphics serial1 入队");
    Check(queue.Enqueue(payload + 1, &owner, CountingRelease, c1,           "mq5-c1"),     "MQ-5 compute 在飞入队");
    Check(queue.Enqueue(payload + 2, &owner, CountingRelease, forged_slot,  "mq5-forged"), "MQ-5 伪造槽位入队");
    Check(queue.Enqueue(payload + 3, &owner, CountingRelease, unregistered, "mq5-foreign"),"MQ-5 未登记身份入队");
    Check(queue.Enqueue(payload + 4, &owner, CountingRelease, old_gen,      "mq5-oldgen"), "MQ-5 旧代际入队");

    const uint64 unknown_before = queue.GetStats().unknown_kept;

    // graphics serial1 已被证明（记录可能已回收）⇒ 结构 + 水位放行；
    // compute 仍在飞 ⇒ Pending 保留；其余三条 ⇒ Unknown 保留。
    Check(1 == queue.Pump(&bench.oracle), "MQ-5 只释放合法 Complete（恰好 1 条）");
    Check(1 == g_released_count, "MQ-5 伪造/未登记/旧代际不得触发释放");
    Check(g_last_payload == payload + 0, "MQ-5 释放的是 graphics serial1");
    Check(4u == queue.PendingCount(), "MQ-5 其余四条保留");
    Check(queue.GetStats().unknown_kept == unknown_before + 3,
          "MQ-5 三条不可判定逐条计入 unknown_kept（在飞那条算 Pending 不计）");

    // compute 完成后只释放它自己；graphics 的伪造凭据永远不放。
    bench.probe.complete_queue   = kMqCompute;
    bench.probe.complete_through = 1;
    Check(1 == queue.Pump(&bench.oracle), "MQ-5 compute 完成后释放它自己那一条");
    Check(2 == g_released_count, "MQ-5 累计释放 2 条");
    Check(g_last_payload == payload + 1, "MQ-5 第二次释放的是 compute 的载荷");
    Check(3u == queue.PendingCount(), "MQ-5 三条不可判定永久保留");
    Check(0 == queue.Pump(&bench.oracle), "MQ-5 再泵动不得释放任何保留条目");
    Check(2 == g_released_count, "MQ-5 释放必须恰好一次");
}

/// MQ-6：贡献者在清域阶段一次性交还全部证据来源 —— 清空后一律 Unknown，
///        既不伪造完成，也不触碰已交还的来源；重新登记后判定恢复。
void TestMultiQueueClearDropsAllSources()
{
    ResetReleaseProbe();

    MqBench bench;
    Check(bench.RegisterAll(), "MQ-6 注册三条环并登记三个来源");

    GpuSubmissionToken tg, tc, tu;
    Check(BenchSubmit(bench.tracker, kMqGraphics, &tg), "MQ-6 graphics 提交");
    Check(BenchSubmit(bench.tracker, kMqCompute,  &tc), "MQ-6 compute 提交");
    Check(BenchSubmit(bench.tracker, kMqUpload,   &tu), "MQ-6 upload 提交");

    bench.probe.complete_queue   = kMqGraphics;
    bench.probe.complete_through = 1;
    Check(bench.oracle.GetCount() == 3u, "MQ-6 清空前三个来源");
    Check(bench.oracle.Query(tg) == SubmissionCompletion::Complete,
          "MQ-6 清空前 graphics 可判完成（缺陷前提：清空必须真的抹掉这条证据）");

    DeferredRetirementQueue queue;
    int payload[3] = {};
    int owner      = 0;
    Check(queue.Enqueue(payload + 0, &owner, CountingRelease, tg, "mq6-g"), "MQ-6 graphics 入队");
    Check(queue.Enqueue(payload + 1, &owner, CountingRelease, tc, "mq6-c"), "MQ-6 compute 入队");
    Check(queue.Enqueue(payload + 2, &owner, CountingRelease, tu, "mq6-u"), "MQ-6 upload 入队");

    bench.oracle.Clear();
    Check(bench.oracle.GetCount() == 0u, "MQ-6 清空后来源数归零");
    Check(!bench.oracle.Contains(kMqGraphics), "MQ-6 清空后 graphics 身份不在册");
    Check(!bench.oracle.Contains(kMqCompute),  "MQ-6 清空后 compute 身份不在册");
    Check(!bench.oracle.Contains(kMqUpload),   "MQ-6 清空后 upload 身份不在册");
    Check(bench.oracle.GetSource(0) == nullptr, "MQ-6 清空后按序取来源返回空");

    Check(bench.oracle.Query(tg) == SubmissionCompletion::Unknown,
          "MQ-6 清空后即便 fence 已完成也一律 Unknown（不得沿用旧证据）");
    Check(bench.oracle.Query(tc) == SubmissionCompletion::Unknown, "MQ-6 清空后 compute 判 Unknown");
    Check(bench.oracle.Query(tu) == SubmissionCompletion::Unknown, "MQ-6 清空后 upload 判 Unknown");

    const uint64 unknown_before = queue.GetStats().unknown_kept;
    Check(0 == queue.Pump(&bench.oracle), "MQ-6 清空后泵动不得释放任何记录");
    Check(3u == queue.PendingCount(), "MQ-6 三条全部保留（不伪造完成）");
    Check(queue.GetStats().unknown_kept == unknown_before + 3,
          "MQ-6 三条逐条计入 unknown_kept");
    Check(0 == g_released_count, "MQ-6 清空后零释放");

    bench.oracle.Clear();
    Check(bench.oracle.GetCount() == 0u, "MQ-6 重复清空幂等");
    Check(0 == queue.Pump(&bench.oracle), "MQ-6 重复清空后再泵动仍零释放");

    // 清空不是永久失效：贡献者重新登记后判定必须恢复。
    Check(bench.oracle.Add(&bench.graphics), "MQ-6 清空后可重新登记 graphics");
    Check(bench.oracle.GetCount() == 1u, "MQ-6 重新登记后只有一个来源");
    Check(bench.oracle.Query(tg) == SubmissionCompletion::Complete, "MQ-6 重新登记后 graphics 判定恢复");
    Check(bench.oracle.Query(tc) == SubmissionCompletion::Unknown, "MQ-6 未重新登记的 compute 仍 Unknown");
    Check(1 == queue.Pump(&bench.oracle), "MQ-6 重新登记后只释放 graphics 那一条");
    Check(1 == g_released_count, "MQ-6 恢复后释放恰好一次");
    Check(g_last_payload == payload + 0, "MQ-6 恢复后释放的是 graphics 的载荷");
    Check(2u == queue.PendingCount(), "MQ-6 另外两条仍保留");
}

// ── R11 rh11-gpu-geometry：设备级判定器覆盖全部在册环 ─────────────────────
//
// 钉住的缺陷：退休泵此前按「上传队列 wrapper 身份」逐个登记来源，而派发端
// （`DispatchCredentialRetires`）受理的是渲染目标队列的凭据。**接受面大于证明面**
// ⇒ 那些记录永远 Unknown，既不释放也不报错，一路活到 vkDestroyDevice。
// `Device::CreateQueue` 不追踪 wrapper，调用方无法枚举全部队列，
// 所以只能按设备级 tracker 装配；下面三例钉住覆盖面与全部 fail-closed 闸门。

/// TQ-1：零登记即覆盖全部在册环；并钉住「只登记上传队列」的静默泄漏前提。
void TestTrackerOracleCoversEveryRegisteredRing()
{
    ResetReleaseProbe();

    SubmissionTracker tracker(kOracleGen);
    BenchMultiProbe   probe;
    tracker.SetProbe(&probe);

    Check(tracker.RegisterRing(kMqGraphics, BenchQueue(31), 8), "TQ-1 注册 graphics 环");
    Check(tracker.RegisterRing(kMqCompute,  BenchQueue(32), 8), "TQ-1 注册 compute 环");
    Check(tracker.RegisterRing(kMqUpload,   BenchQueue(33), 8), "TQ-1 注册 upload 环");

    TrackerCompletionOracle oracle(&tracker);   // 没有任何登记：设备级判定器不需要名单

    GpuSubmissionToken tg, tc, tu;
    Check(BenchSubmit(tracker, kMqGraphics, &tg), "TQ-1 graphics 提交");
    Check(BenchSubmit(tracker, kMqCompute,  &tc), "TQ-1 compute 提交");
    Check(BenchSubmit(tracker, kMqUpload,   &tu), "TQ-1 upload 提交");
    Check(tg.submit_serial == 1ull && tc.submit_serial == 1ull && tu.submit_serial == 1ull,
          "TQ-1 三条环首次提交序号相同（跨队列序号不可比的构造前提）");

    Check(oracle.Query(tg) == SubmissionCompletion::Pending, "TQ-1 在飞的 graphics 判 Pending");
    Check(oracle.Query(tc) == SubmissionCompletion::Pending, "TQ-1 在飞的 compute 判 Pending");
    Check(oracle.Query(tu) == SubmissionCompletion::Pending, "TQ-1 在飞的 upload 判 Pending");

    DeferredRetirementQueue queue;
    int payload[3] = {};
    int owner      = 0;
    Check(queue.Enqueue(payload + 0, &owner, CountingRelease, tg, "tq-g"), "TQ-1 graphics 入队");
    Check(queue.Enqueue(payload + 1, &owner, CountingRelease, tc, "tq-c"), "TQ-1 compute 入队");
    Check(queue.Enqueue(payload + 2, &owner, CountingRelease, tu, "tq-u"), "TQ-1 upload 入队");

    Check(0 == queue.Pump(&oracle), "TQ-1 三条都在飞时一条都不许释放");
    Check(3u == queue.PendingCount(), "TQ-1 三条都保留");

    probe.complete_queue   = kMqGraphics;
    probe.complete_through = 1;
    Check(1 == queue.Pump(&oracle), "TQ-1 graphics 完成后只释放它自己那一条");
    Check(g_last_payload == payload + 0, "TQ-1 释放的必须是 graphics 的载荷");
    Check(tracker.GetProvenCompletedSerial(kMqCompute) == 0ull, "TQ-1 compute 水位不得被带推进");
    Check(tracker.GetProvenCompletedSerial(kMqUpload) == 0ull, "TQ-1 upload 水位不得被带推进");

    probe.complete_queue = kMqCompute;
    Check(1 == queue.Pump(&oracle), "TQ-1 compute 完成后只释放它自己那一条");
    Check(g_last_payload == payload + 1, "TQ-1 第二次释放的必须是 compute 的载荷");

    probe.complete_queue = kMqUpload;
    Check(1 == queue.Pump(&oracle), "TQ-1 upload 完成后释放最后一条");
    Check(3 == g_released_count, "TQ-1 三条各释放恰好一次");
    Check(0u == queue.PendingCount(), "TQ-1 队列清空");

    // 缺陷前提与修复对照：同一个队列、同一条已完成的渲染目标凭据，
    // 只登记上传队列的判定器永远放不出来，设备级判定器一轮即收敛。
    GpuSubmissionToken g2;
    Check(BenchSubmit(tracker, kMqGraphics, &g2), "TQ-1 渲染目标队列再次提交");
    probe.complete_queue   = kMqGraphics;
    probe.complete_through = g2.submit_serial;

    BenchSource upload_only;
    upload_only.tracker  = &tracker;
    upload_only.instance = kMqUpload;

    MultiQueueCompletionOracle legacy;
    Check(legacy.Add(&upload_only), "TQ-1 旧形状：只登记上传队列");

    DeferredRetirementQueue leak_queue;
    int leak_payload = 0;
    Check(leak_queue.Enqueue(&leak_payload, &owner, CountingRelease, g2, "tq-leak"),
          "TQ-1 渲染目标凭据入队");

    const uint64 unknown_before = leak_queue.GetStats().unknown_kept;
    Check(0 == leak_queue.Pump(&legacy), "TQ-1 只登记上传队列 ⇒ 渲染目标凭据一条都放不出来");
    Check(1u == leak_queue.PendingCount(), "TQ-1 旧形状下该记录永久保留（静默泄漏）");
    Check(leak_queue.GetStats().unknown_kept == unknown_before + 1,
          "TQ-1 旧形状每轮都计入 unknown_kept");

    Check(1 == leak_queue.Pump(&oracle), "TQ-1 设备级判定器一轮即收敛同一条记录");
    Check(0u == leak_queue.PendingCount(), "TQ-1 修复后队列清空");
    Check(4 == g_released_count, "TQ-1 释放必须恰好一次");
}

/// TQ-2：设备级装配不放宽任何单队列闸门 —— 空 tracker / 无效凭据 / 未登记身份 /
///        旧代际 / 伪造槽位 / 设备丢失。
void TestTrackerOracleKeepsEveryFailClosedGate()
{
    ResetReleaseProbe();

    GpuSubmissionToken invalid;

    const TrackerCompletionOracle null_oracle(nullptr);
    Check(null_oracle.Query(invalid) == SubmissionCompletion::Unknown,
          "TQ-2 无 tracker 一律 Unknown");

    SubmissionTracker tracker(kOracleGen);
    BenchMultiProbe   probe;
    tracker.SetProbe(&probe);
    Check(tracker.RegisterRing(kMqGraphics, BenchQueue(41), 8), "TQ-2 注册环");

    const TrackerCompletionOracle oracle(&tracker);
    Check(oracle.Query(invalid) == SubmissionCompletion::Unknown, "TQ-2 无效凭据一律 Unknown");

    GpuSubmissionToken tg;
    Check(BenchSubmit(tracker, kMqGraphics, &tg), "TQ-2 提交");

    GpuSubmissionToken foreign = tg;
    foreign.queue_instance = 9199ull;
    Check(oracle.Query(foreign) == SubmissionCompletion::Unknown,
          "TQ-2 未登记身份一律 Unknown（覆盖面扩大不等于来者不拒）");

    GpuSubmissionToken old_gen = tg;
    old_gen.device_generation = kOracleGen + 1;
    Check(oracle.Query(old_gen) == SubmissionCompletion::Unknown, "TQ-2 旧设备代际一律 Unknown");

    probe.complete_queue   = kMqGraphics;
    probe.complete_through = 1;
    tracker.ResolveSubmittedRecords();
    Check(tracker.GetProvenCompletedSerial(kMqGraphics) == 1ull, "TQ-2 水位覆盖 serial 1");
    Check(oracle.Query(tg) == SubmissionCompletion::Complete, "TQ-2 合法凭据判完成");

    GpuSubmissionToken forged = tg;
    forged.fence_index = 5;                      // (1-1)%8 == 0，槽位同余不成立
    Check(oracle.Query(forged) == SubmissionCompletion::Unknown,
          "TQ-2 伪造槽位不得借水位放行");

    tracker.MarkDeviceLost(kMqGraphics);
    Check(oracle.Query(tg) == SubmissionCompletion::Unknown, "TQ-2 设备丢失一律 Unknown");
    Check(0 == g_released_count, "TQ-2 全程不得触发任何释放回调");
}

/// TQ-3：判定跟着**环的在册状态**走，而不是跟着 wrapper 对象走。
void TestTrackerOracleFollowsRingRegistration()
{
    ResetReleaseProbe();

    SubmissionTracker tracker(kOracleGen);
    BenchMultiProbe   probe;
    tracker.SetProbe(&probe);
    Check(tracker.RegisterRing(kMqUpload, BenchQueue(51), 8), "TQ-3 注册环");

    const TrackerCompletionOracle oracle(&tracker);

    GpuSubmissionToken tu;
    Check(BenchSubmit(tracker, kMqUpload, &tu), "TQ-3 提交");
    probe.complete_queue   = kMqUpload;
    probe.complete_through = 1;
    Check(oracle.Query(tu) == SubmissionCompletion::Complete,
          "TQ-3 在册环可判完成（判定器全程没有持任何 wrapper 指针）");

    Check(tracker.UnregisterRing(kMqUpload), "TQ-3 注销环身份（wrapper 析构语义）");
    Check(!tracker.IsRingRegistered(kMqUpload), "TQ-3 环已不在册");
    Check(oracle.Query(tu) == SubmissionCompletion::Unknown,
          "TQ-3 环注销后一律 Unknown（不得绕过在册闸门）");

    // 环身份不可复用：UnregisterRing 只翻 wrapper_registered，环与其记录/fence
    // 仍留在表里，所以同身份重登记必然被拒。这条正是「旧凭据不会被后来者背书」的
    // 结构性保证——没有第二个环能顶替已注销身份把旧记录判成完成。
    Check(!tracker.RegisterRing(kMqUpload, BenchQueue(51), 8), "TQ-3 同身份重登记必须被拒");
    Check(!tracker.IsRingRegistered(kMqUpload), "TQ-3 被拒的重登记不得让环回到在册");
    Check(oracle.Query(tu) == SubmissionCompletion::Unknown,
          "TQ-3 旧凭据不会因重登记尝试而恢复可判定");

    // 恢复只能走新身份：新队列 wrapper 拿到新的 queue_instance，与旧凭据天然隔离。
    Check(tracker.RegisterRing(kMqCompute, BenchQueue(52), 8), "TQ-3 新身份可注册");
    GpuSubmissionToken tu2;
    Check(BenchSubmit(tracker, kMqCompute, &tu2), "TQ-3 新身份可继续提交");
    Check(tu2.queue_instance != tu.queue_instance, "TQ-3 新旧凭据身份互不相同");
    probe.complete_queue   = kMqCompute;
    probe.complete_through = tu2.submit_serial;
    Check(oracle.Query(tu2) == SubmissionCompletion::Complete,
          "TQ-3 新身份的新凭据可判完成");
    Check(oracle.Query(tu) == SubmissionCompletion::Unknown,
          "TQ-3 新环的完成水位不得外溢到已注销身份的旧凭据");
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
    TestMultiQueuePerIdentityConvergence();
    TestMultiQueueSamePhysicalQueueWrappers();
    TestMultiQueueRegistrationDiscipline();
    TestMultiQueueDoesNotWeakenSingleQueueGates();
    TestMultiQueueOnlyLegitimateCompleteReleases();
    TestMultiQueueClearDropsAllSources();
    TestTrackerOracleCoversEveryRegisteredRing();
    TestTrackerOracleKeepsEveryFailClosedGate();
    TestTrackerOracleFollowsRingRegistration();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestDeferredRetirementQueue: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestDeferredRetirementQueue: %d 项全部通过 ===", g_passed);
    return 0;
}
