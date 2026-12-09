// TestResourceRetireBook.cpp —— B03：可靠待退休请求与自动重试
//
// 冻结以下结论：
//   R1 无依赖时受理后泵动恰好执行一次；
//   R2 仍有依赖者时记录保留、身份进入 Closing，但既有依赖者可继续借用；
//   R3 依赖解除后无需业务方干预即可自动执行；
//   R4 重复受理幂等，绝不执行两次；
//   R5 容量/无效身份拒绝且状态不变；
//   R6 执行器缺证据（Waiting）时记录保留，证据到位后继续；
//   R7 身份已消亡（RejectedStale）时移除记录但不计执行成功；
//   R8 未绑定依赖图时不可放行（未知不等于无依赖）；
//   R9 Closing 只影响新准入，不提前失效身份或载荷。
//
// 纯 CPU：不依赖设备。运行 `TestResourceRetireBook`，退出码 0 = 通过。

#include <hgl/core/ResourceRetireBook.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    using GeoMap  = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using GeoBorrow = ResourceBorrow<GeometryAssetTag, Payload>;
    using Book    = ResourceRetireBook<GeometryAssetTag>;
    using Handle  = GeometryHandle;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceRetireBook 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    struct ExecCtx
    {
        int calls = 0;
        int retired_calls = 0;
        RetireExecuteStatus next = RetireExecuteStatus::Retired;
    };

    RetireExecuteStatus Execute(void *owner, Handle, void *)
    {
        ExecCtx *ctx = static_cast<ExecCtx *>(owner);

        ++ctx->calls;

        if (ctx->next == RetireExecuteStatus::Retired)
            ++ctx->retired_calls;

        return ctx->next;
    }

    void InitMap(GeoMap &map)
    {
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
    }

    // ── R1：无依赖，受理后执行一次 ──────────────────────────────────────
    void TestExecuteOnce()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        Book book(graph);
        ExecCtx ctx;

        Check(handle.IsValid(), "R1 前置：身份必须有效");
        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "R1 受理必须成功");
        Check(book.IsClosing(handle), "R1 受理后必须进入 Closing");
        Check(book.Pump(&ctx, Execute) == 1, "R1 泵动必须执行一次");
        Check(ctx.retired_calls == 1, "R1 执行器必须恰好成功一次");
        Check(book.PendingCount() == 0, "R1 执行后记录必须移除");
        Check(!book.IsClosing(handle), "R1 执行后不得仍报 Closing");

        Check(book.Pump(&ctx, Execute) == 0, "R1 再次泵动不得重复执行");
        Check(ctx.calls == 1, "R1 执行器不得被重复调用");
    }

    // ── R2/R3：依赖阻塞保留，解除后自动执行 ──────────────────────────────
    void TestDependentBlocksThenRetries()
    {
        GeoMap map; InitMap(map);
        Payload dependent_payload, target_payload;
        const Handle dependent = map.Acquire(&dependent_payload);
        const Handle target    = map.Acquire(&target_payload);

        ResourceDependencyGraph graph;
        Check(graph.Add(ResourceRef::Of(dependent), ResourceRef::Of(target), "test.dependent"),
              "R2 前置：依赖边必须登记");

        Book book(graph);
        ExecCtx ctx;

        Check(book.Request(target) == RetireAcceptStatus::Accepted, "R2 受理必须成功");
        Check(book.Pump(&ctx, Execute) == 0, "R2 有依赖者时不得执行");
        Check(ctx.calls == 0, "R2 执行器不得被调用");
        Check(book.PendingCount() == 1, "R2 阻塞记录必须保留");
        Check(book.GetStats().waiting_dependents == 1, "R2 阻塞必须可归因依赖者");

        // Closing 不失效身份与载荷；既有依赖者仍可借用并完成工作。
        GeoBorrow borrow(map, target);
        Check(borrow.IsValid() && borrow.Get() == &target_payload,
              "R2 Closing 期间既有借用必须仍可工作");

        Check(graph.Remove(ResourceRef::Of(dependent), ResourceRef::Of(target), "test.dependent"),
              "R3 前置：依赖必须可解除");
        Check(book.Pump(&ctx, Execute) == 1, "R3 依赖解除后必须自动执行");
        Check(book.PendingCount() == 0, "R3 执行后记录必须移除");
    }

    // ── R4：重复受理幂等 ─────────────────────────────────────────────────
    void TestDuplicateRequestIdempotent()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        Book book(graph);
        ExecCtx ctx;

        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "R4 首次受理必须成功");
        Check(book.Request(handle) == RetireAcceptStatus::AlreadyPending, "R4 重复受理必须幂等");
        Check(book.PendingCount() == 1, "R4 重复受理不得产生第二条记录");

        Check(book.Pump(&ctx, Execute) == 1, "R4 只应执行一次");
        Check(ctx.calls == 1, "R4 执行器不得被调用两次");
    }

    // ── R5：容量与无效身份拒绝且不改状态 ─────────────────────────────────
    void TestRejectionsAreInert()
    {
        GeoMap map; InitMap(map);
        Payload a_payload, b_payload;
        const Handle a = map.Acquire(&a_payload);
        const Handle b = map.Acquire(&b_payload);

        ResourceDependencyGraph graph;
        Book book(graph);

        Check(book.Request(Handle()) == RetireAcceptStatus::RejectedInvalid,
              "R5 无效身份必须拒绝");
        Check(book.PendingCount() == 0, "R5 无效身份不得留下记录");

        Check(book.SetCapacityLimitForTesting(1), "R5 上限必须可收缩");
        Check(book.Request(a) == RetireAcceptStatus::Accepted, "R5 上限内必须受理");
        Check(book.Request(b) == RetireAcceptStatus::RejectedCapacity, "R5 超限必须显式拒绝");
        Check(book.PendingCount() == 1, "R5 超限不得留下第二条记录");
        Check(!book.IsClosing(b), "R5 被拒身份不得进入 Closing");
        Check(book.IsClosing(a), "R5 已受理身份必须保持 Closing");
        Check(book.GetStats().rejected_capacity == 1, "R5 拒绝必须可归因");
    }

    // ── R6：执行器缺证据时保留 ──────────────────────────────────────────
    void TestWaitingKeepsRecord()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        Book book(graph);
        ExecCtx ctx;

        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "R6 前置：受理必须成功");

        ctx.next = RetireExecuteStatus::Waiting;
        Check(book.Pump(&ctx, Execute) == 0, "R6 缺证据不得计执行成功");
        Check(book.PendingCount() == 1, "R6 缺证据必须保留记录");
        Check(book.GetStats().waiting_evidence == 1, "R6 缺证据必须可归因");
        Check(book.IsClosing(handle), "R6 缺证据期间必须保持 Closing");

        ctx.next = RetireExecuteStatus::Retired;
        Check(book.Pump(&ctx, Execute) == 1, "R6 证据到位后必须自动继续");
        Check(ctx.calls == 2, "R6 每次泵动应尝试一次");
    }

    // ── R7：身份已消亡时移除但不计成功 ───────────────────────────────────
    void TestStaleRemoval()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        Book book(graph);
        ExecCtx ctx;

        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "R7 前置：受理必须成功");

        ctx.next = RetireExecuteStatus::RejectedStale;
        Check(book.Pump(&ctx, Execute) == 0, "R7 陈旧身份不得计执行成功");
        Check(book.PendingCount() == 0, "R7 陈旧记录必须移除");
        Check(book.GetStats().stale_removed == 1, "R7 必须可归因陈旧移除");
        Check(book.GetStats().executed == 0, "R7 不得累加执行成功");
        Check(!book.IsClosing(handle), "R7 移除后不得仍报 Closing");

        // 同一槽位的新代际不得被旧请求影响。
        const Handle next_generation = Handle::Make(handle.Domain(),
            Handle::SlotRef{handle.Index(), handle.Generation() + 1u});
        Check(!book.IsClosing(next_generation), "R7 旧代际请求不得命中新代际");
    }

    // ── R8：未绑定图时不得放行 ──────────────────────────────────────────
    void TestUnboundGraphFailsClosed()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Book book;   // 未绑定依赖图
        ExecCtx ctx;

        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "R8 受理本身必须成功");
        Check(book.Pump(&ctx, Execute) == 0, "R8 无法判定依赖时不得执行");
        Check(ctx.calls == 0, "R8 执行器不得被调用");
        Check(book.PendingCount() == 1, "R8 记录必须保留");
        Check(book.GetStats().waiting_unknown == 1, "R8 必须归因为依赖未知");
    }

    // ── R9：关闭期清账如实报告 ─────────────────────────────────────────
    void TestClearReportsPending()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        Book book(graph);

        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "R9 前置：受理必须成功");
        Check(book.Clear() == 1, "R9 关闭清账必须报告未执行记录");
        Check(book.PendingCount() == 0, "R9 清账后不得残留记录");
        Check(!book.IsClosing(handle), "R9 清账后不得仍报 Closing");
        Check(book.GetStats().executed == 0, "R9 清账不得计作执行成功");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceRetireBook"));

    TestExecuteOnce();
    TestDependentBlocksThenRetries();
    TestDuplicateRequestIdempotent();
    TestRejectionsAreInert();
    TestWaitingKeepsRecord();
    TestStaleRemoval();
    TestUnboundGraphFailsClosed();
    TestClearReportsPending();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceRetireBook: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceRetireBook: %d 项全部通过 ===", g_passed);
    return 0;
}
