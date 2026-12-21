// TestRetirementQueueSource.cpp —— R2-6：共享队列的来源归属与重入保护
//
// 背景（第一轮实测缺陷）：
//   1. `ResourceRetirementRing::Pump` 用共享队列的 `total_released` 差值当自己的
//      销毁数 —— 多个环共用一个队列时会把别人的释放算进自己账上。
//   2. 释放回调里再次 Pump 时，外层正在对同一个数组做 DeleteSwap 迭代，
//      重入迭代会漏项或越界。
//
// 契约：
//   S1 共享队列下，每个环只统计并只释放**自己**的载荷；
//   S2 PendingCount 按来源过滤，不串账；
//   S3 回调内重入 Pump 被延后（返回 0），外层继续正常完成；
//   S4 泵动中 Drain 被拒绝（不得在迭代期间清表）；
//   S5 逐条完成时，未完成的来源不受影响；
//   S6 空 oracle 一律保留（不做猜测）；
//   S7 借用归还发生在泵动回调内部时，等待项留到下一轮且恰好销毁一次。
//
// 纯 CPU：用可控 oracle 驱动，不依赖设备。
// 运行：`TestRetirementQueueSource`，退出码 0 = 全部通过。

#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    /// 载荷析构钩子：用来在「释放回调正在执行」这一时刻插入动作（默认不启用）。
    void (*g_on_payload_destroy)() = nullptr;

    struct Payload
    {
        static int alive;
        static int destroyed;

        Payload() { ++alive; }
        ~Payload()
        {
            ++destroyed;
            --alive;

            if (g_on_payload_destroy)
                g_on_payload_destroy();
        }
    };

    int Payload::alive = 0;
    int Payload::destroyed = 0;

    using GeoMap = GenerationalSlotMap<GeometryAssetTag, Payload>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRetirementQueueSource 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    class TestOracle final : public SubmissionCompletionOracle
    {
    public:

        SubmissionCompletion result = SubmissionCompletion::Complete;

        SubmissionCompletion Query(const GpuSubmissionToken &) const override
        {
            return result;
        }
    };

    GpuSubmissionToken MakeToken(const uint64 serial)
    {
        GpuSubmissionToken token;
        token.queue_instance    = 1;
        token.device_generation = 1;
        token.submit_serial     = serial;
        token.fence_index       = 0;
        token.submitted         = 1;
        return token;
    }

    // ── S1/S2：共享队列的来源归属 ────────────────────────────────────────
    void TestPerSourceAccounting()
    {
        GeoMap left_slots;
        GeoMap right_slots;

        left_slots.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        right_slots.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        DeferredRetirementQueue shared;

        ResourceRetirementRing<GeometryAssetTag, Payload> left(left_slots, shared);
        ResourceRetirementRing<GeometryAssetTag, Payload> right(right_slots, shared);

        Payload *lp = new Payload();
        Payload *rp = new Payload();

        const GeometryHandle lh = left.Acquire(lp);
        const GeometryHandle rh = right.Acquire(rp);

        Check(left.Retire(lh, MakeToken(1)), "S1 左环退役必须成功");
        Check(right.Retire(rh, MakeToken(2)), "S1 右环退役必须成功");

        Check(shared.PendingCount() == 2, "S2 共享队列必须共有 2 条");
        Check(left.PendingRetirementCount() == 1, "S2 左环只应看到自己的 1 条");
        Check(right.PendingRetirementCount() == 1, "S2 右环只应看到自己的 1 条");

        TestOracle complete;

        const int left_released = left.Pump(&complete);
        Check(left_released == 1, "S1 左环只能释放自己的 1 条");
        Check(left.GetStats().destroyed == 1, "S1 左环销毁数必须为 1");

        // 关键：右环的载荷不得被左环的泵动销毁，也不得计入左环。
        Check(Payload::destroyed == 1, "S1 左环泵动不得销毁右环的载荷");
        Check(right.PendingRetirementCount() == 1, "S1 右环的退役记录必须仍在");

        const int right_released = right.Pump(&complete);
        Check(right_released == 1, "S1 右环必须能释放自己的 1 条");
        Check(right.GetStats().destroyed == 1, "S1 右环销毁数必须为 1（不含左环的）");
        Check(Payload::destroyed == 2, "S1 两条都必须恰好销毁一次");
        Check(shared.PendingCount() == 0, "S1 全部完成后共享队列必须清空");
    }

    // ── S5：逐条完成 ─────────────────────────────────────────────────────
    void TestPartialCompletion()
    {
        GeoMap slots;
        slots.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        DeferredRetirementQueue queue;
        ResourceRetirementRing<GeometryAssetTag, Payload> ring(slots, queue);

        Payload *first  = new Payload();
        Payload *second = new Payload();

        Check(ring.Retire(ring.Acquire(first), MakeToken(1)), "S5 第一条退役必须成功");
        Check(ring.Retire(ring.Acquire(second), MakeToken(2)), "S5 第二条退役必须成功");

        TestOracle pending;
        pending.result = SubmissionCompletion::Pending;

        Check(ring.Pump(&pending) == 0, "S5 未完成时不得释放");
        Check(ring.PendingRetirementCount() == 2, "S5 两条都必须保留");

        TestOracle unknown;
        unknown.result = SubmissionCompletion::Unknown;

        Check(ring.Pump(&unknown) == 0, "S5 Unknown 一律保留（不猜完成）");
        Check(ring.PendingRetirementCount() == 2, "S5 Unknown 不得出队");
        Check(queue.GetStats().unknown_kept >= 2, "S5 Unknown 保留必须计数");

        TestOracle complete;
        Check(ring.Pump(&complete) == 2, "S5 全部完成后必须释放 2 条");
        Check(ring.PendingRetirementCount() == 0, "S5 完成后队列必须清空");
    }

    // ── S6：空 oracle ────────────────────────────────────────────────────
    void TestNullOracleKeepsEverything()
    {
        GeoMap slots;
        slots.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        DeferredRetirementQueue queue;
        ResourceRetirementRing<GeometryAssetTag, Payload> ring(slots, queue);

        Payload *payload = new Payload();
        Check(ring.Retire(ring.Acquire(payload), MakeToken(1)), "S6 前置：退役必须成功");

        Check(ring.Pump(nullptr) == 0, "S6 没有判定依据时不得释放");
        Check(ring.PendingRetirementCount() == 1, "S6 记录必须保留");
    }

    // ── S3/S4：重入与泵动中的 Drain ──────────────────────────────────────
    DeferredRetirementQueue *         g_probe_queue  = nullptr;
    const SubmissionCompletionOracle *g_probe_oracle = nullptr;
    int                               g_inner_pump   = -1;
    bool                              g_inner_drain  = true;

    /// 在释放回调内部重入 Pump 与 Drain。
    void ProbeRelease(void *, void *)
    {
        g_inner_pump = g_probe_queue->Pump(g_probe_oracle);

        ValueArray<DeferredRetirementQueue::Record> out;
        g_inner_drain = g_probe_queue->Drain(out);
    }

    void TestReentrancyAndDrainGuard()
    {
        DeferredRetirementQueue queue;
        TestOracle complete;

        int payload_a = 1;
        int payload_b = 2;

        g_probe_queue  = &queue;
        g_probe_oracle = &complete;
        g_inner_pump   = -1;
        g_inner_drain  = true;

        Check(queue.Enqueue(&payload_a, nullptr, &ProbeRelease, MakeToken(1), "a"),
              "S3 第一条入队必须成功");
        Check(queue.Enqueue(&payload_b, nullptr, &ProbeRelease, MakeToken(2), "b"),
              "S3 第二条入队必须成功");

        const int released = queue.Pump(&complete);

        Check(released == 2, "S3 外层必须完成全部 2 条（重入不得漏项）");
        Check(queue.PendingCount() == 0, "S3 完成后队列必须为空");
        Check(g_inner_pump == 0, "S3 回调内重入 Pump 必须延后（返回 0）");
        Check(!g_inner_drain, "S4 泵动中的 Drain 必须被拒绝");

        g_probe_queue  = nullptr;
        g_probe_oracle = nullptr;
    }
    // ── S6：来源身份稳定，不随同址重建串账 ───────────────────────────────
    void TestSourceIdentityIsStable()
    {
        GeoMap slots;
        slots.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        DeferredRetirementQueue queue;

        uint64 first_id = 0;

        {
            ResourceRetirementRing<GeometryAssetTag, Payload> first(slots, queue);
            first_id = first.SourceIdentityForTesting();
            Check(first_id != 0, "S6 来源身份必须非 0");

            Payload *p = new Payload();
            Check(first.Retire(first.Acquire(p), MakeToken(1)), "S6 前置：退役必须成功");
            Check(first.PendingRetirementCount() == 1, "S6 前置：本环必须看到自己的记录");
        }

        // 新环（可能与旧环同址）：不得认领旧记录，也不得共用来源身份。
        ResourceRetirementRing<GeometryAssetTag, Payload> second(slots, queue);
        Check(second.SourceIdentityForTesting() != first_id,
              "S6 同址重建必须得到不同来源身份");
        Check(second.PendingRetirementCount() == 0,
              "S6 新环不得看到旧环的待退役记录");

        // 旧记录仍可由共享队列观察（不会凭空消失）。
        Check(queue.PendingCount() == 1, "S6 旧记录必须仍在共享队列中");
    }

    // ── S7：借用归还发生在泵动回调内部（rh2-retirement-pump）──────────────
    //
    // 环的 Pump 先关联借用归还、再泵队列。若归还发生在队列释放回调内部，
    // 本轮的关联已经做过 —— 那条等待项必须留到下一轮，既不得丢，也不得
    // 在同一轮里被重复投递。

    ResourceBorrow<GeometryAssetTag, Payload> *g_borrow_to_return = nullptr;

    void ReturnBorrowDuringDestroy()
    {
        if (g_borrow_to_return)
            g_borrow_to_return->Reset();
    }

    void TestBorrowReturnDuringPump()
    {
        // mode 0：经队列投递（Reserve/Commit/票据）；mode 1：CPU-only 环直接销毁。
        for (int mode = 0; mode < 2; ++mode)
        {
            const bool cpu_only_ring = (mode == 1);

            const int alive_before     = Payload::alive;
            const int destroyed_before = Payload::destroyed;

            GeoMap slots;
            slots.BindDomain(GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

            DeferredRetirementQueue queue;
            ResourceRetirementRing<GeometryAssetTag, Payload> ring(slots, queue, cpu_only_ring);

            Payload *a = new Payload();
            Payload *b = new Payload();

            const auto ha = ring.Acquire(a);
            const auto hb = ring.Acquire(b);

            ResourceBorrow<GeometryAssetTag, Payload> borrow(slots, hb);

            Check(ring.Retire(hb, MakeToken(2)), "S7 带借用退役必须成功");
            Check(ring.WaitingBorrowCount() == 1, "S7 借用未归还前必须留在等待表");
            Check(ring.Retire(ha, MakeToken(1)), "S7 另一条退役必须成功");
            Check(ring.PendingRetirementCount() == 1, "S7 只有无借用的一条进了队列");

            g_borrow_to_return   = &borrow;
            g_on_payload_destroy = &ReturnBorrowDuringDestroy;

            TestOracle complete;
            Check(ring.Pump(&complete) == 1, "S7 首轮只释放已入队的一条");

            g_on_payload_destroy = nullptr;
            g_borrow_to_return   = nullptr;

            Check(Payload::destroyed == destroyed_before + 1, "S7 首轮恰好销毁一个载荷");
            Check(!borrow.IsValid(), "S7 回调内归还必须生效");
            Check(ring.WaitingBorrowCount() == 1, "S7 泵动中归还的等待项必须留到下一轮");
            Check(ring.PendingRetirementCount() == 0, "S7 本轮不得把等待项重复投进队列");

            // 下一轮：关联后按环的声明选择投递路径，两条路径都只销毁一次。
            const int second = ring.Pump(&complete);
            Check(second == (cpu_only_ring ? 0 : 1),
                  "S7 CPU-only 环直接销毁（不经队列）；否则经队列恰好投递一次");
            Check(ring.WaitingBorrowCount() == 0, "S7 等待表必须清空");
            Check(ring.PendingRetirementCount() == 0, "S7 队列必须清空");
            Check(Payload::destroyed == destroyed_before + 2, "S7 两个载荷合计各销毁恰好一次");
            Check(Payload::alive == alive_before, "S7 不得泄漏载荷");
            Check(ring.GetStats().destroyed == 2, "S7 环的销毁账必须记满两条");
        }
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestRetirementQueueSource"));

    TestPerSourceAccounting();
    TestPartialCompletion();
    TestNullOracleKeepsEverything();
    TestReentrancyAndDrainGuard();
    TestSourceIdentityIsStable();
    TestBorrowReturnDuringPump();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestRetirementQueueSource: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRetirementQueueSource: %d 项全部通过 ===", g_passed);
    return 0;
}
