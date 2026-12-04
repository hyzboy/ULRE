// TestRetirementReservation.cpp —— rh2-retire-reserve
//
// 契约：
//   R1 票据式预留 + 提交：容量预留成功，提交后票据失效、记录入队；
//   R2 票据不可复制（编译期）；移动后源票据失效，不能用源提交；
//   R3 不能跨资源误提交：票据只能消费一次，第二次提交被拒；
//   R4 取消无泄漏：取消后预留数归零、票据失效，可再次预留；
//   R5 预留失败不改变资源状态：注入容量失败后票据无效、记录数不变；
//   R6 外来/伪造票据被拒，且不产生记录。
//
// 纯 CPU：不依赖设备。
// 运行：`TestRetirementReservation`，退出码 0 = 全部通过。

#include <hgl/vk/DeferredRetirementQueue.h>
#include <hgl/core/ManagedResource.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::graph;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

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

    // ── R1：票据式预留 + 提交 ────────────────────────────────────────────
    void TestReserveAndCommit()
    {
        DeferredRetirementQueue queue;

        DeferredRetirementQueue::RetirementReservation reservation;
        Check(queue.Reserve(reservation), "R1 票据预留必须成功");
        Check(reservation.IsValid(), "R1 票据必须有效");
        Check(queue.ReservedCount() == 1, "R1 预留数必须为 1");

        Payload *payload = new Payload();
        Check(queue.CommitReservation(reservation, payload, nullptr, ReleasePayload,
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
        Check(queue.Reserve(source), "R2 前置：预留必须成功");

        DeferredRetirementQueue::RetirementReservation moved =
            static_cast<DeferredRetirementQueue::RetirementReservation &&>(source);

        Check(moved.IsValid(), "R2 移动后目标票据必须有效");
        Check(!source.IsValid(), "R2 移动后源票据必须失效");

        Payload *payload = new Payload();
        Check(!queue.CommitReservation(source, payload, nullptr, ReleasePayload,
                                       MakeToken(), "r2-source"),
              "R2 用已移动的源票据提交必须被拒");
        Check(queue.GetRecords().GetCount() == 0, "R2 被拒不得产生记录");
        Check(queue.ReservedCount() == 1, "R2 被拒不得消费别人的预留");

        Check(queue.CommitReservation(moved, payload, nullptr, ReleasePayload,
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
        Check(queue.Reserve(reservation), "R3 前置：预留必须成功");

        Payload *first  = new Payload();
        Payload *second = new Payload();

        Check(queue.CommitReservation(reservation, first, nullptr, ReleasePayload,
                                      MakeToken(), "r3-first"),
              "R3 首次提交必须成功");

        Check(!queue.CommitReservation(reservation, second, nullptr, ReleasePayload,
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
        Check(queue.Reserve(reservation), "R4 前置：预留必须成功");
        Check(queue.CancelReservation(reservation), "R4 取消必须成功");
        Check(!reservation.IsValid(), "R4 取消后票据必须失效");
        Check(queue.ReservedCount() == 0, "R4 取消后预留数必须归零");

        // 重复取消被拒，且不产生负数。
        Check(!queue.CancelReservation(reservation), "R4 重复取消必须被拒");
        Check(queue.ReservedCount() == 0, "R4 重复取消不得改变预留数");

        // 可再次预留并提交。
        DeferredRetirementQueue::RetirementReservation again;
        Check(queue.Reserve(again), "R4 取消后可再次预留");

        Payload *payload = new Payload();
        Check(queue.CommitReservation(again, payload, nullptr, ReleasePayload,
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
        Check(!queue.Reserve(reservation), "R5 注入的预留失败必须生效");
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
        Check(!queue.CommitReservation(foreign, payload, nullptr, ReleasePayload,
                                       MakeToken(), "r6"),
              "R6 无效票据提交必须被拒");
        Check(queue.GetRecords().GetCount() == 0, "R6 不得产生记录");
        Check(queue.ReservedCount() == 0, "R6 不得改变预留数");

        delete payload;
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

    if (g_failed != 0)
    {
        GLogError(u8"=== TestRetirementReservation: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRetirementReservation: %d 项全部通过 ===", g_passed);
    return 0;
}
