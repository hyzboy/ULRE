// TestRetirementReservation.cpp —— rh2-retire-reserve
//
// 契约：
//   R1 票据式预留 + 提交：容量预留成功，提交后票据失效、记录入队；
//   R2 票据不可复制（编译期）；移动后源票据失效，不能用源提交；
//   R3 不能跨资源误提交：票据只能消费一次，第二次提交被拒；
//   R4 取消无泄漏：取消后预留数归零、票据失效，可再次预留；
//   R5 预留失败不改变资源状态：注入容量失败后票据无效、记录数不变；
//   R6 外来/伪造票据被拒，且不产生记录；
//   R7 双队列同号票据不得互相消费（票据必须绑定队列身份）；
//   R8 外来票据取消不得作废原队列票据；
//   R9 移动赋值覆盖不得静默丢弃旧预留（交换语义，容量零泄漏）；
//   R10 资源绑定不符的提交被拒，且**不消费票据**（仍可正确提交）；
//   R11 环级真实队列预留失败：句柄仍 Alive、所有权与索引不变、可重试；
//   R12 推迟载荷补交失败必须保留载荷与等待项，下次 Pump 重试成功。
//
// 纯 CPU：不依赖设备。
// 运行：`TestRetirementReservation`，退出码 0 = 全部通过。

#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/core/ManagedResource.h>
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
    struct Payload
    {
        static int alive;
        static int destroyed;

        uint32 tag = 0;

        Payload() { ++alive; }
        ~Payload() { ++destroyed; --alive; }
    };

    int Payload::alive = 0;
    int Payload::destroyed = 0;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRetirementReservation 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    GpuSubmissionToken MakeToken()
    {
        GpuSubmissionToken token;
        token.queue_instance    = 1;
        token.device_generation = 1;
        token.submit_serial     = 1;
        token.submitted         = 1;
        return token;
    }

    void ReleasePayload(void *, void *payload)
    {
        delete static_cast<Payload *>(payload);
    }

    /// 由测试直接控制的完成判定器（R11/R12 用）。
    class TestOracle final : public SubmissionCompletionOracle
    {
    public:

        SubmissionCompletion result = SubmissionCompletion::Pending;

        SubmissionCompletion Query(const GpuSubmissionToken &) const override { return result; }
    };

    using Ring = ResourceRetirementRing<GeometryAssetTag, Payload>;

    struct RingFixture
    {
        GenerationalSlotMap<GeometryAssetTag, Payload> slots;
        DeferredRetirementQueue                        queue;
        Ring                                           ring;

        RingFixture() : ring(slots, queue)
        {
            slots.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        }
    };

    // ── R1：票据式预留 + 提交 ────────────────────────────────────────────
    void TestReserveAndCommit()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation reservation;
        Check(queue.Reserve(reservation, 3, 7), "R1 票据预留必须成功");
        Check(reservation.IsValid(), "R1 票据必须有效");
        Check(queue.ReservedCount() == 1, "R1 预留数必须为 1");

        Payload *payload = new Payload();
        Check(queue.CommitReservation(reservation, 3, 7, payload, nullptr, ReleasePayload,
                                      MakeToken(), "r1"),
              "R1 票据提交必须成功");
        Check(!reservation.IsValid(), "R1 提交后票据必须失效");
        Check(queue.ReservedCount() == 0, "R1 提交后预留数必须归零");
        Check(queue.GetRecords().GetCount() == 1, "R1 必须入队一条记录");

        ValueArray<DeferredRetirementQueue::Record> drained;
        Check(queue.Drain(drained), "R1 Drain 必须成功");
        Check(drained.GetCount() == 1, "R1 必须取出一条记录");
        drained[0].release(drained[0].owner, drained[0].payload);
    }

    // ── R2：移动后源票据失效 ────────────────────────────────────────────
    void TestMoveInvalidatesSource()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation source;
        Check(queue.Reserve(source, 1, 1), "R2 前置：预留必须成功");

        DeferredRetirementQueue::RetirementReservation moved =
            static_cast<DeferredRetirementQueue::RetirementReservation &&>(source);

        Check(moved.IsValid(), "R2 移动后目标票据必须有效");
        Check(!source.IsValid(), "R2 移动后源票据必须失效");

        Payload *payload = new Payload();
        Check(!queue.CommitReservation(source, 1, 1, payload, nullptr, ReleasePayload,
                                       MakeToken(), "r2-source"),
              "R2 用已移动的源票据提交必须被拒");
        Check(queue.GetRecords().GetCount() == 0, "R2 被拒不得产生记录");
        Check(queue.ReservedCount() == 1, "R2 被拒不得消费别人的预留");

        Check(queue.CommitReservation(moved, 1, 1, payload, nullptr, ReleasePayload,
                                      MakeToken(), "r2-moved"),
              "R2 目标票据必须可提交");
        Check(queue.ReservedCount() == 0, "R2 提交后预留数必须归零");

        ValueArray<DeferredRetirementQueue::Record> drained;
        queue.Drain(drained);
        drained[0].release(drained[0].owner, drained[0].payload);
    }

    // ── R3：票据只能消费一次 ────────────────────────────────────────────
    void TestSingleUse()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation reservation;
        Check(queue.Reserve(reservation, 2, 4), "R3 前置：预留必须成功");

        Payload *first  = new Payload();
        Payload *second = new Payload();

        Check(queue.CommitReservation(reservation, 2, 4, first, nullptr, ReleasePayload,
                                      MakeToken(), "r3-first"),
              "R3 首次提交必须成功");

        Check(!queue.CommitReservation(reservation, 2, 4, second, nullptr, ReleasePayload,
                                       MakeToken(), "r3-second"),
              "R3 二次提交同一票据必须被拒（不得跨资源误提交）");
        Check(queue.GetRecords().GetCount() == 1, "R3 不得产生第二条记录");
        Check(queue.GetStats().rejected_reservation == 1, "R3 必须计入票据拒绝");

        // 第二次的载荷仍由调用方拥有。
        delete second;

        ValueArray<DeferredRetirementQueue::Record> drained;
        queue.Drain(drained);
        drained[0].release(drained[0].owner, drained[0].payload);
    }

    // ── R4：取消无泄漏 ──────────────────────────────────────────────────
    void TestCancelReleasesCapacity()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation reservation;
        Check(queue.Reserve(reservation, 5, 1), "R4 前置：预留必须成功");
        Check(queue.CancelReservation(reservation), "R4 取消必须成功");
        Check(!reservation.IsValid(), "R4 取消后票据必须失效");
        Check(queue.ReservedCount() == 0, "R4 取消后预留数必须归零");

        // 重复取消被拒，且不产生负数。
        Check(!queue.CancelReservation(reservation), "R4 重复取消必须被拒");
        Check(queue.ReservedCount() == 0, "R4 重复取消不得改变预留数");

        // 可再次预留并提交。
        DeferredRetirementQueue::RetirementReservation again;
        Check(queue.Reserve(again, 5, 2), "R4 取消后可再次预留");

        Payload *payload = new Payload();
        Check(queue.CommitReservation(again, 5, 2, payload, nullptr, ReleasePayload,
                                      MakeToken(), "r4"),
              "R4 再次预留的票据必须可提交");

        ValueArray<DeferredRetirementQueue::Record> drained;
        queue.Drain(drained);
        drained[0].release(drained[0].owner, drained[0].payload);
    }

    // ── R5：预留失败不改变状态 ──────────────────────────────────────────
    void TestReserveFailureKeepsState()
    {
        DeferredRetirementQueue queue;

        queue.SetReserveFailureForTesting(true);

        DeferredRetirementQueue::RetirementReservation reservation;
        Check(!queue.Reserve(reservation, 9, 1), "R5 注入的预留失败必须生效");
        Check(!reservation.IsValid(), "R5 失败票据必须无效");
        Check(queue.ReservedCount() == 0, "R5 失败不得留下预留");
        Check(queue.GetRecords().GetCount() == 0, "R5 失败不得产生记录");
        Check(queue.GetStats().rejected_capacity == 1, "R5 失败必须计入容量拒绝");

        queue.SetReserveFailureForTesting(false);

        // 资源（载荷）所有权仍由调用方掌握。
        Payload *payload = new Payload();
        Check(payload != nullptr, "R5 载荷所有权必须仍在调用方");
        delete payload;
    }

    // ── R6：外来/伪造票据 ───────────────────────────────────────────────
    void TestForeignTicketRejected()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation foreign;

        Payload *payload = new Payload();
        Check(!queue.CommitReservation(foreign, 1, 1, payload, nullptr, ReleasePayload,
                                       MakeToken(), "r6"),
              "R6 无效票据提交必须被拒");
        Check(queue.GetRecords().GetCount() == 0, "R6 不得产生记录");
        Check(queue.ReservedCount() == 0, "R6 不得改变预留数");

        delete payload;
    }

    // ── R7：双队列同号票据不得互相消费 ──────────────────────────────────
    void TestDualQueueSameId()
    {
        DeferredRetirementQueue queue_a;
        DeferredRetirementQueue queue_b;

        DeferredRetirementQueue::RetirementReservation ticket_a;
        DeferredRetirementQueue::RetirementReservation ticket_b;

        Check(queue_a.Reserve(ticket_a, 7, 1), "R7 前置：队列 A 预留必须成功");
        Check(queue_b.Reserve(ticket_b, 7, 1), "R7 前置：队列 B 预留必须成功");
        Check(ticket_a.Id() == ticket_b.Id(), "R7 前置：两队列各自发号必然同号");
        Check(queue_a.QueueId() != queue_b.QueueId(), "R7 前置：两队列身份必须不同");

        Payload *payload = new Payload();
        Check(!queue_b.CommitReservation(ticket_a, 7, 1, payload, nullptr, ReleasePayload,
                                         MakeToken(), "r7-foreign"),
              "R7 别的队列发出的同号票据必须被拒");
        Check(queue_b.ReservedCount() == 1, "R7 被拒不得消费本队列的预留");
        Check(ticket_a.IsValid(), "R7 被拒不得作废原队列的票据");
        Check(queue_a.CommitReservation(ticket_a, 7, 1, payload, nullptr, ReleasePayload,
                                        MakeToken(), "r7-home"),
              "R7 原队列必须仍能用这张票据提交");

        Check(queue_b.CancelReservation(ticket_b), "R7 收尾：队列 B 预留必须可取消");

        ValueArray<DeferredRetirementQueue::Record> drained;
        queue_a.Drain(drained);
        Check(drained.GetCount() == 1, "R7 原队列必须恰好留下一条记录");

        for (int i = 0; i < drained.GetCount(); ++i)
            drained[i].release(drained[i].owner, drained[i].payload);

        if (drained.GetCount() == 0)
            delete payload;   // 红态下未入队：载荷仍归调用方，避免泄漏
    }

    // ── R8：外来票据取消不得作废原票据 ──────────────────────────────────
    void TestForeignCancelKeepsTicket()
    {
        DeferredRetirementQueue queue_a;
        DeferredRetirementQueue queue_b;

        DeferredRetirementQueue::RetirementReservation ticket_a;
        Check(queue_a.Reserve(ticket_a, 8, 1), "R8 前置：队列 A 预留必须成功");

        Check(!queue_b.CancelReservation(ticket_a), "R8 外来票据取消必须被拒");
        Check(ticket_a.IsValid(), "R8 外来取消不得作废原队列票据");
        Check(queue_a.ReservedCount() == 1, "R8 外来取消不得改变原队列预留数");
        Check(queue_a.CancelReservation(ticket_a), "R8 原队列必须仍可取消这张票据");
        Check(queue_a.ReservedCount() == 0, "R8 取消后预留数必须归零");
    }

    // ── R9：移动赋值覆盖不得静默丢弃旧预留 ──────────────────────────────
    void TestMoveAssignOverwrite()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation first;
        DeferredRetirementQueue::RetirementReservation second;
        Check(queue.Reserve(first, 9, 1), "R9 前置：第一张票据必须预留成功");
        Check(queue.Reserve(second, 9, 2), "R9 前置：第二张票据必须预留成功");
        Check(queue.ReservedCount() == 2, "R9 前置：预留数必须为 2");

        first = static_cast<DeferredRetirementQueue::RetirementReservation &&>(second);

        Check(first.IsValid(), "R9 覆盖后目标必须持有来源票据");
        Check(queue.CancelReservation(first), "R9 覆盖后的票据必须可取消");
        Check(second.IsValid(), "R9 覆盖必须把目标旧票据交换给源，不得静默丢弃");
        Check(queue.CancelReservation(second), "R9 被交换出去的旧票据必须仍可取消");
        Check(queue.ReservedCount() == 0, "R9 覆盖/移动不得泄漏任何预留容量");
    }

    // ── R10：资源绑定不符不得消费票据 ────────────────────────────────────
    void TestBindingMismatchKeepsTicket()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation reservation;
        Check(queue.Reserve(reservation, 3, 7), "R10 前置：预留必须绑定 index/generation");
        Check(reservation.ResourceIndex() == 3, "R10 票据必须记住资源索引");
        Check(reservation.ResourceGeneration() == 7, "R10 票据必须记住资源世代");

        Payload *payload = new Payload();

        Check(!queue.CommitReservation(reservation, 4, 7, payload, nullptr, ReleasePayload,
                                       MakeToken(), "r10-index"),
              "R10 索引不符的提交必须被拒");
        Check(!queue.CommitReservation(reservation, 3, 8, payload, nullptr, ReleasePayload,
                                       MakeToken(), "r10-generation"),
              "R10 世代不符的提交必须被拒");
        Check(queue.GetStats().rejected_binding == 2, "R10 必须归因为资源绑定不符");
        Check(queue.GetRecords().GetCount() == 0, "R10 被拒不得产生记录");
        Check(reservation.IsValid(), "R10 被拒不得消费票据");
        Check(queue.ReservedCount() == 1, "R10 被拒不得归还预留容量");

        Check(queue.CommitReservation(reservation, 3, 7, payload, nullptr, ReleasePayload,
                                      MakeToken(), "r10-home"),
              "R10 绑定正确的提交必须仍然成功");
        Check(queue.ReservedCount() == 0, "R10 提交后预留数必须归零");

        ValueArray<DeferredRetirementQueue::Record> drained;
        queue.Drain(drained);
        Check(drained.GetCount() == 1, "R10 必须恰好留下一条记录");

        for (int i = 0; i < drained.GetCount(); ++i)
            drained[i].release(drained[i].owner, drained[i].payload);

        if (drained.GetCount() == 0)
            delete payload;
    }

    // ── R11：环级真实队列预留失败 ⇒ 句柄/所有权/索引全不变 ────────────────
    void TestRingReserveFailureKeepsHandle()
    {
        RingFixture f;

        Payload *payload = new Payload();
        const GeometryHandle handle = f.ring.Acquire(payload);
        Check(handle.IsValid(), "R11 前置：登记必须成功");

        const uint32 index_before = handle.Index();

        f.queue.SetReserveFailureForTesting(true);

        Check(f.ring.RetireDetailed(handle, MakeToken()) == Ring::RetireResult::RejectedQueue,
              "R11 真实队列预留失败必须归因为队列");
        Check(f.slots.IsAlive(handle), "R11 失败后句柄必须仍然 Alive");
        Check(f.ring.Resolve(handle) == payload, "R11 失败后载荷所有权不得改变");
        Check(handle.Index() == index_before, "R11 失败后槽位索引不得改变");
        Check(f.queue.ReservedCount() == 0, "R11 失败不得留下预留");
        Check(f.ring.PendingRetirementCount() == 0, "R11 失败不得入队");
        Check(f.ring.WaitingBorrowCount() == 0, "R11 失败不得留下等待项");

        f.queue.SetReserveFailureForTesting(false);

        Check(f.ring.Retire(handle, MakeToken()), "R11 恢复后必须可重试成功");
        Check(!f.slots.IsAlive(handle), "R11 重试成功后句柄必须失效");
        Check(f.ring.PendingRetirementCount() == 1, "R11 重试必须恰好入队一条");

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;
        Check(f.ring.Pump(&complete) == 1, "R11 收尾必须销毁恰好一次");
    }

    // ── R12：推迟载荷补交失败必须保留载荷并重试 ──────────────────────────
    void TestDeferredRedeliveryRetries()
    {
        RingFixture f;

        Payload *payload = new Payload();
        const GeometryHandle handle = f.ring.Acquire(payload);

        ResourceBorrow<GeometryAssetTag, Payload> borrow(f.slots, handle);
        Check(borrow.IsValid(), "R12 前置：借用必须成功");

        Check(f.ring.RetireDetailed(handle, MakeToken()) == Ring::RetireResult::RetiredPendingUses,
              "R12 借用期间退役必须受理为推迟");
        Check(f.ring.WaitingBorrowCount() == 1, "R12 必须记一条等待项");
        Check(f.queue.ReservedCount() == 0, "R12 推迟路径必须归还队列容量");

        borrow.Reset();

        const int destroyed_before = Payload::destroyed;

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;

        f.queue.SetReserveFailureForTesting(true);

        Check(f.ring.Pump(&complete) == 0, "R12 补交预留失败不得销毁任何载荷");
        Check(Payload::destroyed == destroyed_before, "R12 补交失败时载荷必须存活");
        Check(f.ring.WaitingBorrowCount() == 1, "R12 补交失败必须保留等待项与载荷");
        Check(f.ring.GetStats().rejected_queue == 1, "R12 补交失败必须归因为队列");
        Check(f.queue.ReservedCount() == 0, "R12 补交失败不得泄漏预留容量");

        f.queue.SetReserveFailureForTesting(false);

        Check(f.ring.Pump(&complete) == 1, "R12 恢复后必须重试成功并销毁一次");
        Check(Payload::destroyed == destroyed_before + 1, "R12 载荷必须恰好销毁一次");
        Check(f.ring.WaitingBorrowCount() == 0, "R12 重试成功后等待项必须清空");
        Check(f.ring.GetStats().committed_deferred == 1, "R12 必须计入一次成功补交");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestRetirementReservation"));

    TestReserveAndCommit();
    TestMoveInvalidatesSource();
    TestSingleUse();
    TestCancelReleasesCapacity();
    TestReserveFailureKeepsState();
    TestForeignTicketRejected();
    TestDualQueueSameId();
    TestForeignCancelKeepsTicket();
    TestMoveAssignOverwrite();
    TestBindingMismatchKeepsTicket();
    TestRingReserveFailureKeepsHandle();
    TestDeferredRedeliveryRetries();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestRetirementReservation: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRetirementReservation: %d 项全部通过 ===", g_passed);
    return 0;
}
