// TestResourceRetirementDrain.cpp —— C02：管理器侧「份额 → 准入 → 退休」泵动入口
//
// 冻结以下结论：
//   D1 待交接身份被交给退休簿，注册表不再保留该身份；
//   D2 仍有依赖者时退休簿保留记录，报告如实归因；
//   D3 依赖解除后，同一入口再次泵动即自动完成退休，不需要业务方干预；
//   D4 身份已失效的待交接记录被回收，失败交接不丢责任；
//   D5 报告字段反映本轮真实发生的行为（不是累计值）。
//
// 纯 CPU：不依赖设备。运行 `TestResourceRetirementDrain`，退出码 0 = 通过。

#include <hgl/core/ResourceRetirementDrain.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/thread/Thread.h>

#include "TestThreadTeardown.h"
#include <hgl/time/Time.h>
#include <hgl/sync/Atomic.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;
using hgl::test::StopThreadOrExit;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    using Map     = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using Drains  = ResourceRetirementDrain<GeometryAssetTag>;
    using Holders = ResourceHolderRegistry<GeometryAssetTag>;
    using Book    = ResourceRetireBook<GeometryAssetTag>;
    using Handle  = GeometryHandle;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestResourceRetirementDrain 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    struct ExecCtx
    {
        Map *map = nullptr;
        int calls = 0;
        int retired = 0;
    };

    RetireExecuteStatus Execute(void *owner, Handle handle, void *)
    {
        ExecCtx *ctx = static_cast<ExecCtx *>(owner);
        ++ctx->calls;

        if (!ctx->map->Release(handle))
            return RetireExecuteStatus::Waiting;

        ++ctx->retired;
        return RetireExecuteStatus::Retired;
    }

    // ── D1/D5：正常交接后一轮完成 ───────────────────────────────────────
    void TestHandoffAndRetire()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D1 前置：退休簿必须绑定管理域");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(handle, share) == HolderAcquireStatus::Ok,
                  "D1 前置：取得份额");
        }

        Check(holders.HasPendingReturn(handle), "D1 前置：最后归还必须留下待交接身份");

        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport first = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(first.pending_seen == 1 && first.pending_available == 1 && first.handed_off == 1,
              "D1 待交接身份必须交给退休簿，且普查数与收集数一致");
        Check(first.pending_after == 0, "D1 收敛后注册表不得保留该身份");
        Check(!holders.HasPendingReturn(handle), "D1 收敛后不得仍报待交接");
        Check(first.reaped == 1, "D1 身份失效后必须回收待交接记录");
        Check(first.retired == 1 && first.book_pending == 0,
              "D1 无依赖者时必须当轮完成退休");
        Check(ctx.calls == 1 && ctx.retired == 1, "D1 执行器必须恰好成功一次");
        Check(!map.IsAlive(handle), "D1 退休后身份必须失效");
        Check(first.Clean(), "D1 一轮干净收敛必须可判定");

        const ResourceDrainReport again = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(again.pending_seen == 0 && again.retired == 0 && ctx.calls == 1,
              "D1 重复泵动不得再次执行");
    }

    // ── D2/D3：依赖阻塞后自动推进 ───────────────────────────────────────
    void TestDependencyBlocksThenDrains()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload dependent_payload;
        Payload target_payload;
        const Handle dependent = map.Acquire(&dependent_payload);
        const Handle target = map.Acquire(&target_payload);

        ResourceDependencyGraph graph;
        Check(graph.Add(ResourceRef::Of(dependent), ResourceRef::Of(target), "drain.test"),
              "D2 前置：依赖边必须登记");

        Holders holders;
        Book book(graph);
        Check(book.BindDomain(domain), "D2 前置：退休簿必须绑定管理域");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(target, share) == HolderAcquireStatus::Ok,
                  "D2 前置：取得目标份额");
        }

        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport blocked = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(blocked.handed_off == 1 && blocked.retired == 0 && ctx.calls == 0,
              "D2 有依赖者时不得执行退休");
        Check(blocked.book_pending == 1, "D2 记录必须留在退休簿");
        Check(book.GetStats().waiting_dependents == 1, "D2 阻塞必须可归因依赖者");
        Check(!blocked.Clean(), "D2 未收敛时不得报告干净");

        Check(graph.Remove(ResourceRef::Of(dependent), ResourceRef::Of(target), "drain.test"),
              "D3 前置：依赖必须可解除");

        const ResourceDrainReport done = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(done.retired == 1 && done.book_pending == 0 && ctx.calls == 1,
              "D3 依赖解除后同一入口必须自动完成");
        Check(!map.IsAlive(target), "D3 退休后目标身份必须失效");
        Check(map.IsAlive(dependent), "D3 不得误伤依赖方");
    }

    // ── D4：死身份的待交接记录被回收，失败交接不丢责任 ──────────────────
    void TestStalePendingIsReaped()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload dead_payload;
        Payload live_payload;
        const Handle dead = map.Acquire(&dead_payload);
        const Handle live = map.Acquire(&live_payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D4 前置：退休簿必须绑定管理域");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(dead, share) == HolderAcquireStatus::Ok, "D4 前置：死身份份额");
        }
        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(live, share) == HolderAcquireStatus::Ok, "D4 前置：活身份份额");
        }

        Check(map.Release(dead) == &dead_payload, "D4 前置：死身份已失效");

        Check(book.SetCapacityLimitForTesting(0), "D4 前置：退休簿容量耗尽");
        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport full = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(full.handoff_rejected == 1 && full.handed_off == 0,
              "D4 容量不足必须拒绝在世身份的交接");
        Check(full.handoff_stale == 1, "D4 失效身份的交接必须被单独归因");
        Check(full.reaped == 1, "D4 身份已失效的待交接记录必须被回收");
        Check(full.pending_after == 1 && holders.HasPendingReturn(live),
              "D4 在世身份的责任不得被清掉");
        Check(ctx.calls == 0, "D4 未接管的身份不得被退休");

        book.ClearCapacityLimitForTesting();
        Check(!book.HasCapacityLimit(), "D4 前置：恢复生产动态预算");

        const ResourceDrainReport retry = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(retry.handed_off == 1 && retry.handoff_rejected == 0 && retry.retired == 1,
              "D4 失败交接必须在下一轮自动重试并完成");
        Check(retry.pending_after == 0 && retry.book_pending == 0 && retry.Clean(),
              "D4 重试后必须完全收敛");
    }
    // ── D7：最后份额归还与准入关闭必须是同一事务 ─────────────────────────
    // 装好同步交接钩子后，「份额归零」与「关闭新持有/新依赖准入」发生在同一次
    // 归还调用内：不存在「已决定退休但还能被新依赖者登记」的窗口。
    void TestLateDependentThenHandoff()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload target_payload, early_payload, late_payload, after_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle early  = map.Acquire(&early_payload);
        const Handle late   = map.Acquire(&late_payload);
        const Handle after  = map.Acquire(&after_payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D7 前置：退休簿必须绑定管理域");

        LastReturnHandoff<GeometryAssetTag> handoff(holders, domain, book);
        handoff.Install();

        // 既有依赖者必须在归还之前登记：这才是「允许继续完成工作」的那类关系。
        Check(graph.Add(ResourceRef::Of(early), ResourceRef::Of(target), "early"),
              "D7 前置：既有依赖必须已登记");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(target, share) == HolderAcquireStatus::Ok,
                  "D7 前置：取得最后一份份额");
        }

        // 归还这一调用返回时，退休请求必须**已经**受理并关闭了准入。
        Check(handoff.accepted == 1 && handoff.rejected == 0,
              "D7 最后一次归还必须当场完成交接");
        Check(holders.HasPendingReturn(target), "D7 待交接身份必须保留到身份失效");
        Check(book.PendingCount() == 1 && book.IsClosing(target),
              "D7 归还返回时退休簿必须已受理（受理即关闭准入）");
        Check(holders.GetStats().last_return_handoff_ok == 1,
              "D7 当场交接必须可诊断");

        {
            ResourceHolderShare<GeometryAssetTag> probe;
            Check(holders.Acquire(target, probe) == HolderAcquireStatus::Closing,
                  "D7 归还后不得再取得新份额");
        }
        Check(!graph.Add(ResourceRef::Of(late), ResourceRef::Of(target), "late"),
              "D7 归还后不得再登记新依赖（窗口必须已关闭）");

        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport first = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(first.handoff_idempotent == 1,
              "D7 泵动必须识别已当场交接的记录（幂等，不重复受理）");
        Check(first.retired == 0 && ctx.calls == 0, "D7 有依赖者时不得退休");
        Check(first.book_pending == 1 && !first.Clean(), "D7 记录必须保留且不得报告干净");

        Check(graph.Remove(ResourceRef::Of(early), ResourceRef::Of(target), "early"),
              "D7 前置：解除既有依赖");

        const ResourceDrainReport done = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(done.retired == 1 && ctx.calls == 1, "D7 依赖解除后必须自动完成退休");
        Check(done.pending_after == 0 && done.book_pending == 0 && done.Clean(),
              "D7 完成后不得留下待交接或准入关闭");
        Check(!map.IsAlive(target), "D7 退休后目标身份必须失效");
        Check(map.IsAlive(early) && map.IsAlive(late) && map.IsAlive(after),
              "D7 不得误伤任何依赖方");

        handoff.Uninstall();
    }

    // ── D7c：当场交接被拒必须如实报告「未受理」，且责任与准入状态都保留 ──────
    // 归还返回 ReleasedLast 时调用方可以认为「退休已受理、准入已关闭」；
    // 钩子被拒时这个结论是假的，必须返回 HandoffDeferred，而不是把失败糊成成功。
    void TestHandoffRejectedReportsDeferred()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D7c 前置：退休簿必须绑定管理域");

        // 域不一致 ⇒ 钩子必然拒绝（WrongDomain）。
        LastReturnHandoff<GeometryAssetTag> wrong(holders, domain + 7u, book);
        wrong.Install();

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(handle, share) == HolderAcquireStatus::Ok,
                  "D7c 前置：取得最后一份份额");

            Check(share.Release() == HolderReleaseStatus::HandoffDeferred,
                  "D7c 当场交接被拒必须返回 HandoffDeferred（不得冒充 ReleasedLast）");
        }

        Check(wrong.rejected == 1 && wrong.accepted == 0,
              "D7c 钩子必须真的被拒");
        Check(holders.HasPendingReturn(handle),
              "D7c 责任必须以 pending_return 完整保留");
        Check(!book.IsClosing(handle),
              "D7c 未受理时不得假装准入已关闭");
        Check(holders.GetStats().last_return_handoff_failed == 1,
              "D7c 失败必须可诊断");

        {
            ResourceHolderShare<GeometryAssetTag> probe;
            Check(holders.Acquire(handle, probe) == HolderAcquireStatus::Closing,
                  "D7c 待交接身份不得再发放新份额");
        }

        // 说明（已知残余，见 c02-handoff-close-on-reject）：本边界关闭的是**份额准入**
        // （pending_return 阻断新份额）。**依赖准入**的关闭点在退休簿受理时，因此钩子被拒
        // 的那一刻依赖图仍可登记新依赖 —— 该缺口已单独立项，不在此处假装已闭合。

        wrong.Uninstall();

        ExecCtx ctx;
        ctx.map = &map;
        const ResourceDrainReport retry = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(retry.handed_off == 1 && retry.retired == 1 && retry.Clean(),
              "D7c 泵动必须补交并收敛");
        Check(!map.IsAlive(handle), "D7c 补交后身份必须失效");
    }

    // ── D7d：份额容量耗尽必须显式拒绝且不改变既有账 ─────────────────────────
    void TestAcquireCapacityRejected()
    {
        Holders holders;

        Check(holders.SetCapacityLimitForTesting(2), "D7d 前置：容量必须可设");

        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload a_payload, b_payload, c_payload;
        const Handle a = map.Acquire(&a_payload);
        const Handle b = map.Acquire(&b_payload);
        const Handle c = map.Acquire(&c_payload);

        ResourceHolderShare<GeometryAssetTag> sa, sb, sc;
        Check(holders.Acquire(a, sa) == HolderAcquireStatus::Ok, "D7d 第一份必须成功");
        Check(holders.Acquire(b, sb) == HolderAcquireStatus::Ok, "D7d 第二份必须成功");

        const Holders::Stats before = holders.GetStats();

        Check(holders.Acquire(c, sc) == HolderAcquireStatus::Capacity,
              "D7d 超出容量必须显式拒绝");
        const Holders::Stats after = holders.GetStats();
        Check(after.live_shares == before.live_shares,
              "D7d 被拒不得改变在世份额数");
        Check(after.rejected_capacity == before.rejected_capacity + 1,
              "D7d 被拒必须可诊断");
        Check(!sc.IsValid(), "D7d 被拒不得交出有效份额");

        sa = ResourceHolderShare<GeometryAssetTag>();

        // 归还最后一份后该身份进入**待交接**：责任仍在注册表上，因此仍占用一席。
        // 容量不得因为「份额数暂时看起来少了一个」而凭空放宽。
        Check(holders.Acquire(c, sc) == HolderAcquireStatus::Capacity,
              "D7d 待交接身份必须继续占用容量（不得凭空放宽上限）");
        Check(holders.GetStats().pending_returns == 1,
              "D7d 待交接身份必须被计数");
        Check(holders.GetStats().live_shares == 1,
              "D7d 在世份额数必须如实减少");
    }

    // ── D9：并发关闭契约——先停新调用、再关图，绝不「边用边拆」 ─────────────
    //
    // 反例形态：工作线程还在 Add/Remove，主线程直接销毁图 ⇒ UAF。
    // 生产契约是：① 关图（`TryCloseAdmitted`/`Close`）之后所有新调用 fail-closed；
    // ② 使用者必须退出（线程 join）之后才允许析构图。本用例按此顺序执行，
    // 并验证关闭期间的多线程调用不会破坏账目。
    struct GraphWorkerCtx
    {
        ResourceDependencyGraph *graph = nullptr;
        Handle dependent;
        Handle dependency;

        // 跨线程共享的计数器必须是原子的：主线程读取它们做断言，与工作线程
        // 的写入并发。之前的普通 int 构成数据竞争，断言结果不可信。
        atom<int>  attempts{0};
        atom<int>  accepted{0};
        atom<int>  rejected{0};
        atom<int>  iterations{0};
        atom_bool warmed{false};   ///< 主线程可开始关闭的确定性信号
        atom_bool stop{false};     ///< 主线程要求工作线程退出
    };

    class GraphWorker final : public Thread
    {
        GraphWorkerCtx *ctx = nullptr;

    public:

        explicit GraphWorker(GraphWorkerCtx *c) : ctx(c) {}

        bool Execute() override
        {
            if (!ctx || !ctx->graph)
                return false;

            for (int i = 0; i < 4000; ++i)
            {
                if (ctx->stop.load())
                    break;

                ++ctx->iterations;

                const char *reason = "concurrent";

                if (ctx->graph->Add(ResourceRef::Of(ctx->dependent),
                                    ResourceRef::Of(ctx->dependency), reason))
                {
                    ++ctx->accepted;
                    ctx->graph->Remove(ResourceRef::Of(ctx->dependent),
                                       ResourceRef::Of(ctx->dependency), reason);
                }
                else
                    ++ctx->rejected;

                const int attempts = ++ctx->attempts;

                // 已经证明「关闭前的并发登记确实被接受」⇒ 放主线程前进。
                if (ctx->accepted.load() > 0 && attempts >= 200)
                    ctx->warmed.store(true);
            }

            ctx->warmed.store(true);   // 无论正常结束还是提前退出，都不让主线程空等
            return false;   // Execute 返回 false 才表示线程结束（否则会被反复调用）
        }
    };

    void TestConcurrentCloseStopsNewCalls()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload dependent_payload, dependency_payload;
        const Handle dependent  = map.Acquire(&dependent_payload);
        const Handle dependency = map.Acquire(&dependency_payload);

        // 图活在堆上，且**只在线程 join 之后**销毁 —— 这就是生产契约的顺序。
        ResourceDependencyGraph *graph = new ResourceDependencyGraph();

        GraphWorkerCtx ctx;
        ctx.graph      = graph;
        ctx.dependent  = dependent;
        ctx.dependency = dependency;

        GraphWorker worker(&ctx);
        Check(worker.Start(), "D9 前置：工作线程必须能启动");

        // 有界等待一个确定性信号，而不是「睡一会儿再看计数」。
        for (int spin = 0; spin < 2000 && !ctx.warmed.load(); ++spin)
            SleepSecond(0.001);

        Check(ctx.attempts.load() > 0 && ctx.accepted.load() > 0,
              "D9 前置：关闭前的并发登记必须真的发生并被接受");

        // ① 关闭准入：边还在 ⇒ 必须先被拒；工作线程可能仍在跑。
        uint32 edges = 0;
        const bool admitted_first = graph->TryCloseAdmitted(&edges, nullptr);
        Check(admitted_first || edges > 0,
              "D9 关闭准入若被拒必须如实报告仍有依赖边（不得无归因拒绝）");

        // ② 强制关闭：此后任何新调用都必须 fail-closed。
        graph->Close();
        Check(graph->IsClosed(), "D9 强制关闭后必须报告已关闭");

        StopThreadOrExit(worker, "D9 工作线程必须能正常退出");

        const int accepted_at_close = ctx.accepted.load();

        // ③ 关闭后主线程再调用：必须全部被拒，且账目不变。
        const uint64 rejected_before = graph->GetStats().rejected_closed;

        Check(!graph->Add(ResourceRef::Of(dependent), ResourceRef::Of(dependency), "after-close"),
              "D9 关闭后的新登记必须失败");
        Check(graph->GetStats().rejected_closed > rejected_before,
              "D9 关闭后的拒绝必须可诊断");
        Check(ctx.accepted.load() >= accepted_at_close,
              "D9 关闭不得让已接受的登记凭空消失（计数只增）");

        // ④ 线程已退出 ⇒ 现在才允许销毁图；信标必须随之失效。
        WeakPtr<ResourceDependencyGraphCookie> beacon(graph->ShareLifetime());
        Check(bool(beacon.lock()), "D9 前置：销毁前信标必须可升级");

        delete graph;
        graph = nullptr;

        Check(!beacon.lock(), "D9 图销毁后寿命信标必须锁不住（晚到调用 fail-closed）");
    }

    // ── D7b：当场交接失败必须保留责任并可由泵动补上 ───────────────────────
    void TestHandoffHookFailureKeepsResponsibility()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D7b 前置：退休簿必须绑定管理域");

        // 域不一致 ⇒ 当场交接必然被拒（WrongDomain），责任必须留在注册表。
        LastReturnHandoff<GeometryAssetTag> wrong(holders, domain + 1000u, book);
        wrong.Install();

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(handle, share) == HolderAcquireStatus::Ok,
                  "D7b 前置：取得最后一份份额");
        }

        Check(wrong.rejected == 1 && wrong.accepted == 0,
              "D7b 域不一致时当场交接必须失败");
        Check(holders.GetStats().last_return_handoff_failed == 1,
              "D7b 失败必须可诊断");
        Check(holders.HasPendingReturn(handle) && book.PendingCount() == 0,
              "D7b 失败不得丢掉待交接责任");
        Check(!book.IsClosing(handle), "D7b 未受理时不得假装已关闭准入");

        wrong.Uninstall();

        ExecCtx ctx;
        ctx.map = &map;
        const ResourceDrainReport retry = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(retry.handed_off == 1 && retry.retired == 1 && retry.Clean(),
              "D7b 泵动必须补上当场失败的交接并收敛");
        Check(!map.IsAlive(handle), "D7b 补偿后身份必须失效");
    }

    // ── D8：旧代待交接不得命中同槽新代 ───────────────────────────────────
    void TestStaleGenerationDoesNotHitNewIdentity()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload old_payload, new_payload;
        const Handle old_handle = map.Acquire(&old_payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D8 前置：退休簿必须绑定管理域");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(old_handle, share) == HolderAcquireStatus::Ok,
                  "D8 前置：取得旧代份额");
        }
        Check(holders.HasPendingReturn(old_handle), "D8 前置：旧代进入待交接");

        // 其他路径让旧代先死，再把同槽发给新代。
        Check(map.Release(old_handle) == &old_payload, "D8 前置：旧代身份失效");
        const Handle new_handle = map.Acquire(&new_payload);
        Check(new_handle.IsValid() && new_handle != old_handle,
              "D8 前置：同槽新代必须是不同身份");

        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(report.handoff_stale == 1, "D8 旧代交接必须报为失效身份");
        Check(report.pending_after == 0 && !holders.HasPendingReturn(old_handle),
              "D8 旧代待交接必须被回收");
        Check(ctx.calls == 0 && map.IsAlive(new_handle),
              "D8 旧代退休不得触碰同槽新代");

        ResourceHolderShare<GeometryAssetTag> new_share;
        Check(holders.Acquire(new_handle, new_share) == HolderAcquireStatus::Ok,
              "D8 新代必须能正常取得份额");
    }

    // ── D6：在世份额不得被报告成「关闭干净」 ─────────────────────────────
    void TestLiveShareIsReported()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D6 前置：退休簿必须绑定管理域");

        ResourceHolderShare<GeometryAssetTag> share;
        Check(holders.Acquire(handle, share) == HolderAcquireStatus::Ok,
              "D6 前置：取得长期份额");

        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);

        Check(report.live_shares == 1, "D6 在世份额必须在报告中可见");
        Check(report.pending_seen == 0 && report.retired == 0 && ctx.calls == 0,
              "D6 未归还的份额不得被退休");
        Check(!report.Clean(), "D6 有人仍在用时不得报告关闭干净");
        Check(map.IsAlive(handle), "D6 在世身份必须保持有效");
    }

    // ── D9：收集不完整时不得报告干净 ──────────────────────────────────────
    void TestIncompleteCollectionIsNeverClean()
    {
        // 结构性判定：缺一条待交接身份就意味着「没看到」，而不是「没有」。
        ResourceDrainReport incomplete;
        incomplete.pending_available = 2;
        incomplete.pending_seen      = 0;
        incomplete.copy_failed       = 1;
        Check(!incomplete.Clean(), "D9 收集不完整时不得报告干净");

        ResourceDrainReport missing_without_flag;
        missing_without_flag.pending_available = 2;
        missing_without_flag.pending_seen      = 1;
        Check(!missing_without_flag.Clean(),
              "D9 副本条数少于普查数时同样不得报告干净");

        ResourceDrainReport complete;
        complete.pending_available = 1;
        complete.pending_seen      = 1;
        Check(complete.Clean(), "D9 完整收集且无残留时必须可以判定干净");

        // 真实路径：报告必须把进入时的普查数与实际收集数一起给出，
        // 否则调用方无法判断「空」到底是没有还是一份都没拿到。
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D9 前置：退休簿必须绑定管理域");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(handle, share) == HolderAcquireStatus::Ok,
                  "D9 前置：取得份额");
        }

        Check(holders.HasPendingReturn(handle),
              "D9 前置：最后一份归还必须留下待交接身份");

        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);

        Check(report.pending_available == 1 && report.pending_seen == 1 && report.copy_failed == 0,
              "D9 普查数与收集数必须一致且无失败标记");
        Check(report.retired == 1 && report.Clean(), "D9 单条待交接必须照常收敛");
    }

    // ── D10：显式归还被拒必须保住份额与唯一一份交接预留 ──────────────────
    // 契约：调用方拿回 HandoffDeferred 时，它**仍然持有**该份额，可以稍后重试；
    // 同时注册表只留**一份**待交接责任（重试不得重复累加）。当前实现会清除份额，
    // 于是调用方既无法重试、也无法再归还，责任只能靠泵动碰巧补上 —— 这是红灯。
    void TestRejectedReleaseKeepsShareForRetry()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D10 前置：退休簿必须绑定管理域");

        LastReturnHandoff<GeometryAssetTag> wrong(holders, domain + 11u, book);
        wrong.Install(&graph);

        ResourceHolderShare<GeometryAssetTag> share;
        Check(holders.Acquire(handle, share) == HolderAcquireStatus::Ok,
              "D10 前置：取得最后一份份额");

        Check(share.Release() == HolderReleaseStatus::HandoffDeferred,
              "D10 被拒必须报 HandoffDeferred");
        Check(share.IsValid(), "D10 被拒后调用方必须仍持有份额（否则无法重试）");
        Check(holders.Count(handle) == 1, "D10 被拒后份额数必须仍为 1");
        Check(holders.PendingReturnCount() == 1, "D10 被拒必须留下恰好一份交接预留");

        // 重试仍被拒：预留不得重复累加，份额也不得被清掉。
        Check(share.Release() == HolderReleaseStatus::HandoffDeferred,
              "D10 二次重试仍被拒必须报 HandoffDeferred");
        Check(share.IsValid() && holders.Count(handle) == 1,
              "D10 二次被拒后份额必须仍然存活");
        Check(holders.PendingReturnCount() == 1,
              "D10 重复重试不得累加交接预留");

        Check(!book.IsClosing(handle), "D10 未受理时不得声称准入已关闭");
        Check(book.PendingCount() == 0, "D10 未受理时不得凭空产生退休记录");

        {
            ResourceHolderShare<GeometryAssetTag> probe;
            Check(holders.Acquire(handle, probe) == HolderAcquireStatus::Closing,
                  "D10 待交接身份不得发放新份额");
        }

        // 障碍解除后，同一个份额对象必须能完成归还（不需要额外通道）。
        wrong.Uninstall();

        LastReturnHandoff<GeometryAssetTag> right(holders, domain, book);
        right.Install(&graph);

        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "D10 障碍解除后重试必须被受理为 ReleasedLast");
        Check(!share.IsValid(), "D10 受理后份额必须失效");
        Check(holders.Count(handle) == 0, "D10 受理后份额数必须归零");

        right.Uninstall();

        ExecCtx ctx;
        ctx.map = &map;
        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(report.retired == 1 && report.Clean(), "D10 受理后泵动必须完成退休");
    }

    // ── D11：交接被拒也不得留下可登记依赖的窗口 ─────────────────────────
    // 契约：最后一份份额归还（无论当场受理成功与否）之后，目标身份不得再获得
    // 新的依赖者。当前实现的依赖准入关闭点只在退休簿受理分支，被拒时仍可 Add。
    void TestRejectedHandoffClosesDependencyAdmission()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload target_payload;
        Payload early_payload;
        Payload late_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle early  = map.Acquire(&early_payload);
        const Handle late   = map.Acquire(&late_payload);

        ResourceDependencyGraph graph;

        // 归还之前已经授权的依赖者：必须保留，并能在之后自行解除。
        Check(graph.Add(ResourceRef::Of(early), ResourceRef::Of(target), "D11.early"),
              "D11 前置：既有依赖必须登记成功");

        Holders holders;
        Book book(graph);
        Check(book.BindDomain(domain), "D11 前置：退休簿必须绑定管理域");

        LastReturnHandoff<GeometryAssetTag> wrong(holders, domain + 13u, book);
        wrong.Install(&graph);

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(target, share) == HolderAcquireStatus::Ok,
                  "D11 前置：取得目标最后一份份额");
            Check(share.Release() == HolderReleaseStatus::HandoffDeferred,
                  "D11 前置：当场交接必须被拒");
        }

        Check(!book.IsClosing(target), "D11 前置：被拒时退休簿不得声称已受理");

        // 核心断言：归还已完成（份额归零），新依赖者不得再挂到目标上。
        const uint32 rejected_before = static_cast<uint32>(graph.GetStats().rejected_closing);

        Check(!graph.Add(ResourceRef::Of(late), ResourceRef::Of(target), "D11.late"),
              "D11 归还后不得再登记新依赖（依赖准入必须已关闭）");
        Check(static_cast<uint32>(graph.GetStats().rejected_closing) > rejected_before,
              "D11 拒绝必须归因为 closing，而不是其他错误");

        // 已授权的依赖者不受影响：这是「关闭新准入」而非「作废既有关系」。
        Check(graph.Remove(ResourceRef::Of(early), ResourceRef::Of(target)),
              "D11 既有授权必须仍可解除");

        wrong.Uninstall();

        ExecCtx ctx;
        ctx.map = &map;
        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(report.retired == 1 && report.Clean(), "D11 泵动后必须完成退休");
        Check(!map.IsAlive(target), "D11 退休后目标必须失效");
        Check(map.IsAlive(early) && map.IsAlive(late), "D11 不得误伤其他身份");
    }

    // ── D12：析构归还无法重试，责任必须完整交给管理侧 ────────────────────
    // 与 D10 的显式归还不同，析构时调用方没有任何补救机会；因此责任只能由
    // 注册表保留、由泵动承担。本项确认该通道没有丢责任。
    void TestDestructorDeferredResponsibilityIsOwned()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload payload;
        const Handle handle = map.Acquire(&payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D12 前置：退休簿必须绑定管理域");

        LastReturnHandoff<GeometryAssetTag> wrong(holders, domain + 17u, book);
        wrong.Install(&graph);

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(handle, share) == HolderAcquireStatus::Ok,
                  "D12 前置：取得最后一份份额");
        }   // 析构归还，当场交接被拒

        Check(wrong.rejected == 1, "D12 析构归还必须真的走到当场交接");
        Check(holders.Count(handle) == 0, "D12 析构后份额必须归零");
        Check(holders.PendingReturnCount() == 1, "D12 责任必须完整保留且只有一份");
        Check(book.PendingCount() == 0, "D12 被拒时不得冒充已受理");

        wrong.Uninstall();

        ExecCtx ctx;
        ctx.map = &map;

        // 管理侧用正确域接管：责任可被接管，且在依赖解除后完成物理退休。
        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(report.handed_off == 1 && report.retired == 1 && report.Clean(),
              "D12 管理侧泵动必须接管并完成退休");
        Check(!map.IsAlive(handle), "D12 退休后身份必须失效");
    }

    // ── D13：C02 聚合验收——份额、准入、退休在一次真实事务里不得丢责任 ──────
    // 组合 D10/D11/D12 与依赖阻塞：多份份额 → 被拒交接 → 原地重试 → 准入关闭
    // → 既有授权仍可工作并解除 → 泵动在依赖解除后完成退休 → 全程责任可追。
    void TestRightsRetireAggregateTransaction()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload target_payload, early_payload, late_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle early  = map.Acquire(&early_payload);
        const Handle late   = map.Acquire(&late_payload);

        ResourceDependencyGraph graph;
        Check(graph.Add(ResourceRef::Of(early), ResourceRef::Of(target), "C02.early"),
              "D13 前置：既有依赖必须登记");

        Holders holders;
        Book book(graph);
        Check(book.BindDomain(domain), "D13 前置：退休簿必须绑定管理域");

        LastReturnHandoff<GeometryAssetTag> wrong(holders, domain + 23u, book);
        wrong.Install(&graph);

        ResourceHolderShare<GeometryAssetTag> first, last;

        Check(holders.Acquire(target, first) == HolderAcquireStatus::Ok,
              "D13 第一份份额");
        Check(holders.Acquire(target, last) == HolderAcquireStatus::Ok,
              "D13 第二份份额");
        Check(holders.LiveShareCount() == 2, "D13 必须计两份在世份额");

        // ① 非最后一份：归还不得关闭任何准入。
        Check(first.Release() == HolderReleaseStatus::Released,
              "D13 非最后一份必须报 Released");
        Check(!book.IsClosing(target), "D13 非最后一份不得关闭退休准入");
        Check(graph.Add(ResourceRef::Of(late), ResourceRef::Of(target), "C02.before-last"),
              "D13 仍有在世份额时不得拒绝新依赖");
        Check(graph.Remove(ResourceRef::Of(late), ResourceRef::Of(target)),
              "D13 前置：移除刚登记的依赖");

        // ② 最后一份被拒：份额保留、责任保留、准入立即关闭。
        Check(last.Release() == HolderReleaseStatus::HandoffDeferred,
              "D13 最后一份被拒必须报 HandoffDeferred");
        Check(last.IsValid() && holders.Count(target) == 1,
              "D13 被拒后调用方必须仍持有份额");
        Check(holders.PendingReturnCount() == 1, "D13 责任必须恰好保留一份");
        Check(!book.IsClosing(target), "D13 被拒时退休簿不得假装已受理");

        const uint64 rejected_before = graph.GetStats().rejected_closing;
        Check(!graph.Add(ResourceRef::Of(late), ResourceRef::Of(target), "C02.late"),
              "D13 最后归还后不得再登记新依赖");
        Check(graph.GetStats().rejected_closing > rejected_before,
              "D13 拒绝必须归因为 closing");

        // ③ 既有授权继续有效：登记在归还之前的依赖者不受影响（不是作废既有关系），
        // 其边仍可在之后正常解除。
        {
            const ResourceDependencyGraph::DependencySet snapshot =
                graph.SnapshotDependents(ResourceRef::Of(target));

            Check(snapshot.valid && snapshot.count == 1,
                  "D13 关闭新准入不得作废既有依赖关系");
        }

        // ④ 障碍解除后同一份额原地重试成功，责任转为退休簿受理。
        wrong.Uninstall();

        LastReturnHandoff<GeometryAssetTag> right(holders, domain, book);
        right.Install(&graph);

        Check(last.Release() == HolderReleaseStatus::ReleasedLast,
              "D13 重试必须被受理");
        Check(!last.IsValid() && holders.Count(target) == 0,
              "D13 受理后份额必须归零");

        // ⑤ 仍有依赖者 ⇒ 不得退休，记录保留且责任可追。
        ExecCtx ctx;
        ctx.map = &map;

        const ResourceDrainReport blocked = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(blocked.retired == 0 && ctx.calls == 0,
              "D13 仍有依赖者时不得执行退休");
        Check(blocked.book_pending == 1 && !blocked.Clean(),
              "D13 依赖阻塞时必须保留记录并如实报告未收敛");
        Check(map.IsAlive(target), "D13 阻塞期间目标必须仍然有效");

        // ⑥ 依赖解除后同一入口自动完成，且不误伤其他身份。
        Check(graph.Remove(ResourceRef::Of(early), ResourceRef::Of(target), "C02.early"),
              "D13 依赖必须可解除");

        const ResourceDrainReport done = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(done.retired == 1 && done.book_pending == 0 && done.pending_after == 0,
              "D13 依赖解除后必须完成退休且不留责任");
        Check(done.Clean(), "D13 全部责任结清后必须报告干净");
        Check(!map.IsAlive(target), "D13 退休后目标身份必须失效");
        Check(map.IsAlive(early) && map.IsAlive(late),
              "D13 不得误伤任何其他身份");

        right.Uninstall();
    }

    // ── D14：同一依赖图上多个份额注册表不得互相覆盖闭入探针 ────────────────
    // 真实管理器里几何、图元、字体、SSBO 共享同一个依赖图，各自有自己的份额
    // 注册表。若图只保存「最后一个」外部探针，那么后安装者会让先安装者的
    // 「待交接即关闭准入」失效：该身份最后一份归还后仍能挂上新依赖。
    void TestMultipleRegistriesKeepClosingAdmission()
    {
        using FontMap     = GenerationalSlotMap<FontSourceTag, Payload>;
        using FontHolders = ResourceHolderRegistry<FontSourceTag>;
        using FontBook    = ResourceRetireBook<FontSourceTag>;

        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        Check(map.BindDomain(domain), "D14 前置：几何表必须绑定管理域");

        FontMap font_map;
        const uint64 font_domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Font));
        Check(font_map.BindDomain(font_domain), "D14 前置：字体表必须绑定管理域");

        Payload target_payload, late_payload, font_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle late   = map.Acquire(&late_payload);
        const FontHandle font_handle = font_map.Acquire(&font_payload);

        ResourceDependencyGraph graph;

        Holders holders;
        Book book(graph);
        Check(book.BindDomain(domain), "D14 前置：几何退休簿必须绑定管理域");

        FontHolders font_holders;
        FontBook font_book(graph);
        Check(font_book.BindDomain(font_domain), "D14 前置：字体退休簿必须绑定管理域");

        // 几何交接被拒（域错误）⇒ 只有它的闭入探针能关闭准入；
        // 字体探针随后安装，不得把它覆盖掉。
        LastReturnHandoff<GeometryAssetTag> geometry_handoff(holders, domain + 31u, book);
        Check(geometry_handoff.Install(&graph), "D14 几何探针必须安装成功");

        LastReturnHandoff<FontSourceTag> font_handoff(font_holders, font_domain, font_book);
        Check(font_handoff.Install(&graph), "D14 字体探针必须安装成功");

        // 字体身份取得一份真实份额并保持在世：证明后安装者是活着的注册表，
        // 不是空占位。
        ResourceHolderShare<FontSourceTag> font_share;
        Check(font_holders.Acquire(font_handle, font_share) == HolderAcquireStatus::Ok,
              "D14 字体份额必须可取得");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(target, share) == HolderAcquireStatus::Ok,
                  "D14 几何目标最后一份份额");
            Check(share.Release() == HolderReleaseStatus::HandoffDeferred,
                  "D14 几何交接必须被拒（域错误）");
        }

        Check(holders.PendingReturnCount() == 1,
              "D14 几何责任必须保留");
        Check(!book.IsClosing(target), "D14 被拒时退休簿不得声称已受理");

        const uint64 rejected_before = graph.GetStats().rejected_closing;
        Check(!graph.Add(ResourceRef::Of(late), ResourceRef::Of(target), "D14.late"),
              "D14 几何待交接身份不得再获得新依赖");
        Check(graph.GetStats().rejected_closing > rejected_before,
              "D14 拒绝必须归因为 closing");

        // 卸载后安装者不得顺带撤掉先安装者的探针。
        font_handoff.Uninstall();
        Check(!graph.Add(ResourceRef::Of(late), ResourceRef::Of(target), "D14.after-uninstall"),
              "D14 卸载字体探针后几何准入必须仍然关闭");

        geometry_handoff.Uninstall();
    }

    // ── D15：退休簿容量不足时必须保住份额并可在原地重试 ──────────────────
    void TestHandoffCapacityFailureKeepsShare()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload target_payload, late_payload;
        const Handle target = map.Acquire(&target_payload);
        const Handle late   = map.Acquire(&late_payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D15 前置：退休簿必须绑定管理域");
        Check(book.SetCapacityLimitForTesting(0), "D15 前置：必须能把簿容量压到 0");

        LastReturnHandoff<GeometryAssetTag> handoff(holders, domain, book);
        Check(handoff.Install(&graph), "D15 探针必须安装成功");

        ResourceHolderShare<GeometryAssetTag> share;
        Check(holders.Acquire(target, share) == HolderAcquireStatus::Ok,
              "D15 前置：取得最后一份份额");

        Check(share.Release() == HolderReleaseStatus::HandoffDeferred,
              "D15 容量不足必须报 HandoffDeferred");
        Check(share.IsValid() && holders.Count(target) == 1,
              "D15 容量不足后调用方必须仍持有份额");
        Check(holders.PendingReturnCount() == 1,
              "D15 责任必须恰好保留一份");
        Check(book.PendingCount() == 0, "D15 容量不足时不得凭空产生退休记录");
        Check(!book.IsClosing(target), "D15 未受理时不得声称准入已关闭");

        const uint64 rejected_before = graph.GetStats().rejected_closing;
        Check(!graph.Add(ResourceRef::Of(late), ResourceRef::Of(target), "D15.late"),
              "D15 待交接身份不得再获得新依赖");
        Check(graph.GetStats().rejected_closing > rejected_before,
              "D15 拒绝必须归因为 closing");

        // 清障后同一份额原地重试：必须被受理，不得要求换一条通道。
        Check(book.SetCapacityLimitForTesting(1), "D15 前置：恢复簿容量");
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "D15 容量恢复后重试必须被受理");
        Check(!share.IsValid() && holders.Count(target) == 0,
              "D15 受理后份额必须归零");

        ExecCtx ctx;
        ctx.map = &map;
        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(report.retired == 1 && report.Clean(), "D15 容量恢复后必须完成退休");
        Check(!map.IsAlive(target), "D15 退休后目标身份必须失效");

        handoff.Uninstall();
    }

    // ── D16：未安装钩子时责任仍由注册表承接，之后可由泵动接管 ────────────
    void TestNoHookKeepsResponsibilityForPump()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        map.BindDomain(domain);

        Payload target_payload;
        const Handle target = map.Acquire(&target_payload);

        Holders holders;
        ResourceDependencyGraph graph;
        Book book(graph);
        Check(book.BindDomain(domain), "D16 前置：退休簿必须绑定管理域");

        {
            ResourceHolderShare<GeometryAssetTag> share;
            Check(holders.Acquire(target, share) == HolderAcquireStatus::Ok,
                  "D16 前置：取得最后一份份额");
            Check(share.Release() == HolderReleaseStatus::ReleasedLast,
                  "D16 无钩子时最后归还报 ReleasedLast（责任交给注册表）");
            Check(!share.IsValid(), "D16 归还后份额必须失效");
        }

        Check(holders.Count(target) == 0, "D16 份额必须归零");
        Check(holders.PendingReturnCount() == 1, "D16 责任必须完整保留");
        Check(book.PendingCount() == 0, "D16 未安装钩子时不得假装已受理");
        Check(!book.IsClosing(target), "D16 未受理时不得声称准入已关闭");

        {
            ResourceHolderShare<GeometryAssetTag> probe;
            Check(holders.Acquire(target, probe) == HolderAcquireStatus::Closing,
                  "D16 待交接身份不得发放新份额");
        }

        // 管理侧随后安装钩子并泵动：同一责任必须能被接管，不允许已丢。
        LastReturnHandoff<GeometryAssetTag> handoff(holders, domain, book);
        Check(handoff.Install(&graph), "D16 后装探针必须成功");

        ExecCtx ctx;
        ctx.map = &map;
        const ResourceDrainReport report = Drains::Pump(holders, domain, book, &ctx, Execute);
        Check(report.handed_off == 1 && report.retired == 1 && report.Clean(),
              "D16 后装钩子的泵动必须接管并完成退休");
        Check(!map.IsAlive(target), "D16 退休后目标身份必须失效");

        handoff.Uninstall();
    }

    // ── D17：图先于交接对象销毁时，撤装探针不得解引用旧图 ──────────────────
    // 管理器关闭顺序不保证「交接对象先于依赖图」，因此 Uninstall 必须凭寿命信标
    // 判定图是否仍在世；否则就是把关闭顺序当成内存安全前提。
    void TestHandoffUninstallAfterGraphDestruction()
    {
        Map map;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry));
        Check(map.BindDomain(domain), "D17 前置：几何表必须绑定管理域");

        Holders holders;

        ResourceDependencyGraph *graph = new ResourceDependencyGraph;
        Book *book = new Book(*graph);
        Check(book->BindDomain(domain), "D17 前置：退休簿必须绑定管理域");

        LastReturnHandoff<GeometryAssetTag> handoff(holders, domain, *book);
        Check(handoff.Install(graph), "D17 探针必须安装成功");

        delete graph;                       // 图先亡，交接对象仍装着探针
        handoff.Uninstall();                // 必须安全：不得访问已释放的图

        // 同一交接对象可重新装到新图上，探针仍在工作。
        ResourceDependencyGraph fresh;
        Book fresh_book(fresh);
        Check(fresh_book.BindDomain(domain), "D17 前置：新簿必须绑定管理域");

        LastReturnHandoff<GeometryAssetTag> again(holders, domain, fresh_book);
        Check(again.Install(&fresh), "D17 新图必须能重新安装探针");
        again.Uninstall();

        delete book;                        // 图已亡，簿的析构必须 fail-closed
    }

}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestResourceRetirementDrain"));

    TestHandoffAndRetire();
    TestDependencyBlocksThenDrains();
    TestStalePendingIsReaped();
    TestLateDependentThenHandoff();
    TestHandoffHookFailureKeepsResponsibility();
    TestHandoffRejectedReportsDeferred();
    TestAcquireCapacityRejected();
    TestConcurrentCloseStopsNewCalls();
    TestStaleGenerationDoesNotHitNewIdentity();
    TestLiveShareIsReported();
    TestIncompleteCollectionIsNeverClean();
    TestRejectedReleaseKeepsShareForRetry();
    TestRejectedHandoffClosesDependencyAdmission();
    TestDestructorDeferredResponsibilityIsOwned();
    TestRightsRetireAggregateTransaction();
    TestMultipleRegistriesKeepClosingAdmission();
    TestHandoffCapacityFailureKeepsShare();
    TestNoHookKeepsResponsibilityForPump();
    TestHandoffUninstallAfterGraphDestruction();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestResourceRetirementDrain: %d 项失败 / %d 项检查 ===",
                  g_failed, g_failed + g_passed);
        return 1;
    }

    GLogInfo(u8"=== TestResourceRetirementDrain: %d 项全部通过 ===", g_passed);
    return 0;
}
