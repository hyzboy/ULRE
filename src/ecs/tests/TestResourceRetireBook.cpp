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
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;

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
        GeoMap *map;
        int calls = 0;
        int retired_calls = 0;
        RetireExecuteStatus next = RetireExecuteStatus::Retired;

        explicit ExecCtx(GeoMap &slot_map) : map(&slot_map) {}
    };

    RetireExecuteStatus Execute(void *owner, Handle handle, void *)
    {
        ExecCtx *ctx = static_cast<ExecCtx *>(owner);

        ++ctx->calls;

        if (ctx->next == RetireExecuteStatus::Retired)
        {
            if (!ctx->map->Release(handle))
                return RetireExecuteStatus::Waiting;
            ++ctx->retired_calls;
        }

        return ctx->next;
    }

    void InitMap(GeoMap &map)
    {
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
    }

    // ── R1：无依赖，受理后执行一次 ──────────────────────────────────────
    void TestBookDestructionReleasesProvenGates()
    {
        GeoMap map; InitMap(map);
        Payload target_payload, dependent_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle dependent = map.Acquire(&dependent_payload);
        ResourceDependencyGraph graph;

        {
            Book book(graph);
            Check(book.Request(target) == RetireAcceptStatus::Accepted, "前置：受理退休");
            Check(graph.GetStats().closing_count == 1, "前置：图中必须有一条准入关闭");
        }

        // 身份仍在世：簿先死属于责任丢失，必须保持 fail-closed。
        Check(graph.GetStats().closing_count == 1 &&
              !graph.Add(ResourceRef::Of(dependent), ResourceRef::Of(target), "late"),
              "簿先于请求销毁时不得放开在世身份的准入");
        Book other(graph);
        Check(other.Request(target) == RetireAcceptStatus::RejectedClosing,
              "孤儿准入必须阻止第二个簿重复接管");

        Check(map.Release(target) == &target_payload, "前置：身份失效");
        Check(graph.ReclaimProvenDeadRecords() == 1 && graph.GetStats().closing_count == 0,
              "身份失效后必须能回收孤儿准入");
        const Handle reuse_target = map.Acquire(&target_payload);
        Check(graph.Add(ResourceRef::Of(dependent), ResourceRef::Of(reuse_target), "reuse"),
              "回收孤儿准入后同槽新代际必须可正常登记依赖");
    }

    void TestGraphBeforeBookDestruction()
    {
        GeoMap map; InitMap(map);
        Payload payload, other_payload;
        const Handle handle = map.Acquire(&payload);
        const Handle other  = map.Acquire(&other_payload);

        ExecCtx ctx(map);

        // 图比簿先亡：这是最容易写反的声明顺序。簿必须凭信标判定图已不在，
        // 而不是继续解引用（旧实现会在析构 Clear 里访问已释放对象）。
        Book book;

        {
            ResourceDependencyGraph graph;
            Check(book.Bind(graph), "前置：绑定依赖图");
            Check(book.Request(handle) == RetireAcceptStatus::Accepted, "前置：受理退休");
            Check(graph.GetStats().closing_count == 1, "前置：图中必须有一条准入关闭");
        }

        Check(book.Pump(&ctx, Execute) == 0 && ctx.calls == 0,
              "图先于簿析构时泵动必须 fail-closed，不得调用执行器");
        Check(book.PendingCount() == 1, "无法判定依赖的记录必须保留");
        Check(book.Request(other) == RetireAcceptStatus::RejectedUnavailable,
              "图先于簿析构时不得再受理新的退休");
        Check(book.Clear() == 0, "图先于簿析构时显式清账也不得解引用图");
        Check(book.PendingCount() == 1, "清账失败不得丢掉记录");
    }

    void TestExecuteOnce()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        Book book(graph);
        ExecCtx ctx(map);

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
        ExecCtx ctx(map);

        Check(book.Request(target) == RetireAcceptStatus::Accepted, "R2 受理必须成功");
        Check(book.Pump(&ctx, Execute) == 0, "R2 有依赖者时不得执行");
        Check(ctx.calls == 0, "R2 执行器不得被调用");
        Check(book.PendingCount() == 1, "R2 阻塞记录必须保留");
        Check(book.GetStats().waiting_dependents == 1, "R2 阻塞必须可归因依赖者");

        // Closing 不失效身份与载荷；既有依赖者仍可借用并完成工作。
        {
            GeoBorrow borrow(map, target);
            Check(borrow.IsValid() && borrow.Get() == &target_payload,
                  "R2 Closing 期间既有借用必须仍可工作");
        }

        Check(graph.Remove(ResourceRef::Of(dependent), ResourceRef::Of(target), "test.dependent"),
              "R3 前置：依赖必须可解除");
        Check(book.Pump(&ctx, Execute) == 1, "R3 依赖解除后必须自动执行");
        Check(book.PendingCount() == 0, "R3 执行后记录必须移除");
    }

    struct RegistrationDuringRetire
    {
        ResourceDependencyGraph *graph = nullptr;
        ResourceRef dependent;
        ResourceRef target;
        bool was_admitted = false;
    };

    RetireExecuteStatus TryRegisterDuringRetire(void *owner, Handle, void *)
    {
        RegistrationDuringRetire *ctx = static_cast<RegistrationDuringRetire *>(owner);
        ctx->was_admitted = ctx->graph->Add(ctx->dependent, ctx->target, "late");
        return RetireExecuteStatus::Waiting;
    }

    RetireExecuteStatus ReportTerminalWithoutRelease(void *owner, Handle, void *)
    {
        ExecCtx *ctx = static_cast<ExecCtx *>(owner);
        ++ctx->calls;
        return ctx->next;
    }

    void TestTerminalRequiresInvalidIdentity()
    {
        GeoMap map; InitMap(map);
        Payload target_payload, other_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle other = map.Acquire(&other_payload);
        ResourceDependencyGraph graph;
        Book book(graph);
        ExecCtx ctx(map);
        Check(book.Request(target) == RetireAcceptStatus::Accepted, "前置：受理终态测试");
        Check(book.Pump(&ctx, ReportTerminalWithoutRelease) == 0 &&
              book.PendingCount() == 1 && book.GetStats().waiting_unknown == 1,
              "身份仍在世时不得相信执行器成功报告");
        Check(!graph.Add(ResourceRef::Of(other), ResourceRef::Of(target), "late"),
              "身份未失效时必须保持准入关闭");
        Check(book.Pump(&ctx, ReportTerminalWithoutRelease) == 0 && ctx.calls == 1,
              "终态待核实时不得重复执行");
        Check(map.Release(target) == &target_payload, "前置：权威确认身份失效");
        Check(book.Pump(&ctx, ReportTerminalWithoutRelease) == 1 && ctx.calls == 1,
              "权威确认后应清账而不重复执行");

        const Handle second = map.Acquire(&target_payload);
        ctx.next = RetireExecuteStatus::RejectedStale;
        Check(book.Request(second) == RetireAcceptStatus::Accepted, "前置：受理失效报告测试");
        Check(book.Pump(&ctx, ReportTerminalWithoutRelease) == 0 && book.IsClosing(second),
              "身份仍在世时不得相信陈旧报告");
        Check(map.Release(second) == &target_payload, "前置：第二个身份失效");
        Check(book.Pump(&ctx, ReportTerminalWithoutRelease) == 0 && !book.IsClosing(second),
              "确认失效后清除陈旧请求，不计成功");
    }

    void TestClosingRejectsNewDependents()
    {
        GeoMap map; InitMap(map);
        Payload target_payload, existing_payload, new_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle existing = map.Acquire(&existing_payload);
        const Handle newcomer = map.Acquire(&new_payload);
        ResourceDependencyGraph graph;
        ResourceDependencyLease lease;
        Check(graph.Acquire(ResourceRef::Of(existing), ResourceRef::Of(target), "existing", lease),
              "前置：取得依赖租约");
        Book book(graph);
        Check(book.Request(target) == RetireAcceptStatus::Accepted, "前置：受理退休");
        Check(!graph.Add(ResourceRef::Of(newcomer), ResourceRef::Of(target), "new"),
              "受理后不得添加新依赖");
        ResourceDependencyLease extra;
        Check(!graph.Acquire(ResourceRef::Of(existing), ResourceRef::Of(target), "extra", extra),
              "受理后不得发行新依赖租约");
        Check(lease.Release(), "既有依赖者必须仍可归还");

        RegistrationDuringRetire ctx;
        ctx.graph = &graph;
        ctx.dependent = ResourceRef::Of(newcomer);
        ctx.target = ResourceRef::Of(target);
        Check(book.Pump(&ctx, TryRegisterDuringRetire) == 0, "缺证据必须保留");
        Check(!ctx.was_admitted && book.IsClosing(target),
              "依赖检查与执行之间不得插入新依赖");
    }

    void TestClosingClaimFailureAndRegistrationCommit()
    {
        GeoMap map; InitMap(map);
        Payload target_payload, dependent_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle dependent = map.Acquire(&dependent_payload);
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(graph.SetClosingCapacityForTesting(0), "前置：关闭准入容量耗尽");
        Check(book.Request(target) == RetireAcceptStatus::RejectedCapacity,
              "准入容量不足时不得受理退休");
        Check(book.PendingCount() == 0, "准入失败不得留下记录");

        ResourceDependencySpec spec;
        spec.dependency = ResourceRef::Of(target);
        spec.reason = "prepared";
        Check(graph.ReserveEdgesForRegistration(ResourceRef::Of(dependent), &spec, 1),
              "前置：先预留依赖登记");
        Check(graph.SetClosingCapacityForTesting(1), "前置：恢复准入容量");
        Check(book.Request(target) == RetireAcceptStatus::Accepted, "恢复容量后必须受理");
        Book other(graph);
        Check(other.Request(target) == RetireAcceptStatus::RejectedClosing,
              "其他退休簿不得重复接管身份");
        Check(graph.CommitEdgesForRegistration(ResourceRef::Of(dependent), &spec, 1) == -1,
              "受理后预留的依赖提交必须复检失败");
        Check(graph.DependentCount(ResourceRef::Of(target)) == 0,
              "失败提交不得留下依赖");
    }

    void TestForcedGraphLossIsUnknown()
    {
        GeoMap map; InitMap(map);
        Payload target_payload, dependent_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle dependent = map.Acquire(&dependent_payload);
        ResourceDependencyGraph graph;
        Check(graph.Add(ResourceRef::Of(dependent), ResourceRef::Of(target), "existing"),
              "前置：登记依赖");
        Book book(graph);
        ExecCtx ctx(map);
        Check(book.Request(target) == RetireAcceptStatus::Accepted, "前置：受理退休");
        graph.Clear();
        Check(book.Pump(&ctx, Execute) == 0 && ctx.calls == 0,
              "强制清图后不得把丢失的依赖当成已解除");
        Check(book.PendingCount() == 1 && book.GetStats().waiting_unknown == 1,
              "依赖证据丢失必须保留请求并报告未知");
        graph.Close();
        Check(book.Pump(&ctx, Execute) == 0 && book.GetStats().waiting_unknown == 1,
              "图关闭后不得推断无依赖");

        Payload target2_payload, dependent2_payload;
        const Handle target2 = map.Acquire(&target2_payload);
        const Handle dependent2 = map.Acquire(&dependent2_payload);
        ResourceDependencyGraph other;
        ResourceDependencyLease lease;
        Check(other.Acquire(ResourceRef::Of(dependent2), ResourceRef::Of(target2), "leased", lease),
              "前置：取得第二条租约");
        Book other_book(other);
        Check(other_book.Request(target2) == RetireAcceptStatus::Accepted, "前置：受理第二条退休");
        Check(other.RemoveAllAsDependent(ResourceRef::Of(dependent2)) == 1,
              "前置：强制摘除依赖方");
        Check(other_book.Pump(&ctx, Execute) == 0 && other_book.GetStats().waiting_unknown == 1,
              "强制摘边不得把未归还租约当成完成");
        Check(other.GetStats().closing_count == 1 && other.GetStats().closing_unknown == 1,
              "丢失证据的准入关闭必须可诊断");

        for (int mode = 0; mode < 2; ++mode)
        {
            Payload payload, owner_payload;
            const Handle item = map.Acquire(&payload);
            const Handle owner = map.Acquire(&owner_payload);
            ResourceDependencyGraph forced_graph;
            ResourceDependencyLease forced_lease;
            Check(forced_graph.Acquire(ResourceRef::Of(owner), ResourceRef::Of(item),
                                       "forced", forced_lease), "前置：取得租约");
            Book forced_book(forced_graph);
            Check(forced_book.Request(item) == RetireAcceptStatus::Accepted, "前置：受理退休");
            const int removed = mode == 0
                ? forced_graph.RemoveAllAsDependency(ResourceRef::Of(item))
                : forced_graph.RemoveAllAsDependencyOnDomain(item.Domain());
            Check(removed == 1, "前置：强制摘除被依赖方");
            Check(forced_book.Pump(&ctx, Execute) == 0 &&
                  forced_book.GetStats().waiting_unknown == 1,
                  "按身份或域强制摘边必须保留未知");
        }

        Payload early_payload, early_owner_payload;
        const Handle early = map.Acquire(&early_payload);
        const Handle early_owner = map.Acquire(&early_owner_payload);
        ResourceDependencyGraph early_graph;
        ResourceDependencyLease early_lease;
        Check(early_graph.Acquire(ResourceRef::Of(early_owner), ResourceRef::Of(early),
                                  "early", early_lease), "前置：取得提前摘除的租约");
        Check(early_graph.RemoveAllAsDependent(ResourceRef::Of(early_owner)) == 1,
              "前置：退休受理前强制摘边");
        Book early_book(early_graph);
        Check(early_book.Request(early) == RetireAcceptStatus::RejectedUnavailable &&
              early_book.PendingCount() == 0,
              "受理前丢失的依赖证据不得被当成无依赖");
        Check(early_graph.GetStats().lost_dependencies == 1,
              "受理前丢失的证据必须可诊断");
        ResourceUnloadAdmission admission(early_graph);
        UnloadAdmission result = UnloadAdmission::Allowed;
        admission.Prepare(ResourceRef::Of(early), result);
        Check(result == UnloadAdmission::InvalidTarget &&
              admission.Commit(ResourceRef::Of(early), 0) == UnloadAdmission::InvalidTarget &&
              !admission.CanRetryAfterRelease(ResourceRef::Of(early)),
              "粗粒度卸载准入也不得把丢失的证据当成无依赖");

        Payload overflow_payload, overflow_owner_payload, unrelated_payload;
        const Handle overflow = map.Acquire(&overflow_payload);
        const Handle overflow_owner = map.Acquire(&overflow_owner_payload);
        const Handle unrelated = map.Acquire(&unrelated_payload);
        ResourceDependencyGraph overflow_graph;
        ResourceDependencyLease overflow_lease;
        Check(overflow_graph.SetLostDependencyCapacityForTesting(0) &&
              overflow_graph.Acquire(ResourceRef::Of(overflow_owner), ResourceRef::Of(overflow),
                                     "overflow", overflow_lease),
              "前置：限制丢失证据容量并取得租约");
        Check(overflow_graph.RemoveAllAsDependent(ResourceRef::Of(overflow_owner)) == 1 &&
              overflow_graph.GetStats().lost_dependencies_overflow,
              "证据记录容量不足必须可诊断");
        Book overflow_book(overflow_graph);
        Check(overflow_book.Request(unrelated) == RetireAcceptStatus::RejectedUnavailable,
              "证据记录容量不足时其他身份也不得假定无依赖");
    }

    // ── R4：重复受理幂等 ─────────────────────────────────────────────────
    void TestDuplicateRequestIdempotent()
    {
        GeoMap map; InitMap(map);
        Payload payload;
        const Handle handle = map.Acquire(&payload);

        ResourceDependencyGraph graph;
        Book book(graph);
        ExecCtx ctx(map);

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
        ExecCtx ctx(map);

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
        ExecCtx ctx(map);

        Check(book.Request(handle) == RetireAcceptStatus::Accepted, "R7 前置：受理必须成功");

        ctx.next = RetireExecuteStatus::RejectedStale;
        Check(map.Release(handle) == &payload, "R7 前置：身份确实失效");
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
        ExecCtx ctx(map);

        Check(book.Request(handle) == RetireAcceptStatus::RejectedUnavailable,
              "R8 未绑定依赖图时不能受理");
        Check(book.Pump(&ctx, Execute) == 0, "R8 无法判定依赖时不得执行");
        Check(ctx.calls == 0, "R8 执行器不得被调用");
        Check(book.PendingCount() == 0, "R8 拒绝时不得留下记录");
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
        Check(book.Clear() == 0, "R9 在世身份不得清账");
        Check(book.PendingCount() == 1 && book.IsClosing(handle),
              "R9 在世身份必须保留退休责任");
        Check(map.Release(handle) == &payload, "R9 前置：身份确实失效");
        Check(book.Clear() == 1, "R9 已失效身份可清账");
        Check(book.PendingCount() == 0, "R9 清账后不得残留记录");
        Check(!book.IsClosing(handle), "R9 清账后不得仍报 Closing");
        Check(book.GetStats().executed == 0, "R9 清账不得计作执行成功");
    }
    // ── R10：无法证明图寿命时 fail-closed ────────────────────────────────
    void TestUnprovableGraphLifetimeFailsClosed()
    {
        GeoMap map; InitMap(map);
        Payload payload, dependent_payload;
        const Handle handle = map.Acquire(&payload);
        const Handle dependent = map.Acquire(&dependent_payload);

        ResourceDependencyGraph graph;

        // 信标分配失败 ⇒ 没有任何东西能证明图是否仍在世。
        graph.SetFaultInjectionForTesting(false, false, false, true, false);

        Book book(graph);

        Check(!book.HasLifetimeProof(), "R10 信标创建失败时不得声称已取得寿命证明");
        Check(book.Request(handle) == RetireAcceptStatus::RejectedUnavailable,
              "R10 无法证明图在世时不得受理退休");
        Check(book.PendingCount() == 0, "R10 拒绝时不得留下记录");

        // 拒绝必须发生在关闭准入之前：否则这条身份会被永久拒绝新依赖。
        Check(graph.Add(ResourceRef::Of(dependent), ResourceRef::Of(handle), "after-reject"),
              "R10 受理被拒不得留下准入关闭，既有依赖登记必须仍可用");

        ExecCtx ctx(map);
        Check(book.Pump(&ctx, Execute) == 0, "R10 无法证明图在世时不得执行");
        Check(ctx.calls == 0, "R10 执行器不得被调用");
        Check(book.Clear() == 0, "R10 无法证明图在世时清账必须不动图");

        // 绑定同样必须失败，而不是「先绑上、以后再说」。
        Book second(graph);
        Check(!second.HasLifetimeProof(), "R10 构造期信标失败同样不得留下未经验证的绑定");

        // 故障解除后可以正常绑定并受理。
        graph.SetFaultInjectionForTesting(false, false, false, false, false);
        Check(second.Bind(graph), "R10 故障解除后必须可以重新绑定并取得信标");
        Check(second.Request(handle) == RetireAcceptStatus::Accepted,
              "R10 取得寿命证明后必须可以受理");
    }

}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceRetireBook"));

    TestBookDestructionReleasesProvenGates();
    TestGraphBeforeBookDestruction();
    TestExecuteOnce();
    TestDependentBlocksThenRetries();
    TestClosingRejectsNewDependents();
    TestTerminalRequiresInvalidIdentity();
    TestClosingClaimFailureAndRegistrationCommit();
    TestForcedGraphLossIsUnknown();
    TestDuplicateRequestIdempotent();
    TestRejectionsAreInert();
    TestWaitingKeepsRecord();
    TestStaleRemoval();
    TestUnboundGraphFailsClosed();
    TestUnprovableGraphLifetimeFailsClosed();
    TestClearReportsPending();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceRetireBook: %d 项失败 / %d 项检查 ===", g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceRetireBook: %d 项全部通过 ===", g_passed);
    return 0;
}
