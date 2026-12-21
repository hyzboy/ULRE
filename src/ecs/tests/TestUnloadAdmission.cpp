// TestUnloadAdmission.cpp —— rh2-dependency-admission
//
// 契约：
//   A1 无依赖时准入允许，且不改变任何状态；
//   A2 有依赖时 Blocked，资源身份与拥有关系不变；
//   A3 解除最后一条依赖后可重试并允许；
//   A4 准备与提交之间插入依赖 ⇒ Revalidated（拒绝），不得放行；
//   A5 仍有依赖边时关闭被拒（禁止清图绕过逐个准入）；
//   A6 卸载顺序是「依赖者先、被依赖者后」；
//   A7 字段租约在场时 Blocked，Remove 绕不过去，全部归还后才 Allowed；
//   A8 等量替换（摘 A 换 B，条数不变）必须被身份级复核拒绝；
//   A9 强制清图不得绕过关闭准入（在世租约对象仍在）；
//   A10 登记边准备与提交之间被依赖方失效，提交必须整批拒绝且不留半批边；
//   A11 同端点同 reason 的边被撤销重建（序号变了）也算集合变化；
//   A12 身份级准入下解除最后一条依赖后可重试并允许；
//   A13 卸载顺序必须真的可执行：按序走每一步都已无依赖者，走完两域都能关闭；
//   A14 强制 Close/Clear 摘掉的在世租约必须可归因；
//   A15 并发登记/撤销下快照必须取自同一瞬间，且登记不得丢失。
//
// 纯 CPU：不依赖设备。
// 运行：`TestUnloadAdmission`，退出码 0 = 全部通过。

#include <hgl/core/ResourceUnloadAdmission.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/thread/Thread.h>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;
    };

    struct Fixture
    {
        GenerationalSlotMap<ModelTemplateTag, Payload> templates;
        GenerationalSlotMap<GeometryAssetTag, Payload> geometries;

        ValueArray<Payload *> owned;

        Fixture()
        {
            templates.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::ModelTemplate)));
            geometries.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        }

        ~Fixture()
        {
            for (int i = 0; i < owned.GetCount(); ++i)
                delete owned[i];
        }

        ResourceRef Template()
        {
            Payload *payload = new Payload();
            owned.Add(payload);
            return ResourceRef::Of(templates.Acquire(payload));
        }

        ResourceRef Geometry()
        {
            Payload *payload = new Payload();
            owned.Add(payload);
            return ResourceRef::Of(geometries.Acquire(payload));
        }
    };

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestUnloadAdmission 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    // ── A1：无依赖允许 ───────────────────────────────────────────────────
    void TestAllowedWithoutDependents()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef geo = f.Geometry();

        UnloadAdmission result;
        const uint32 prepared = admission.Prepare(geo, result);

        Check(result == UnloadAdmission::Allowed, "A1 无依赖时必须允许");
        Check(prepared == 0, "A1 依赖者计数必须为 0");
        Check(admission.Commit(geo, prepared) == UnloadAdmission::Allowed,
              "A1 重新校验后必须仍然允许");
        Check(graph.GetStats().edge_count == 0, "A1 不得产生边");
    }

    // ── A2/A3：有依赖阻塞，解除后可重试 ─────────────────────────────────
    void TestBlockedThenRetry()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        Check(graph.Add(tpl, geo, "assemble"), "A2 前置：登记依赖必须成功");

        UnloadAdmission result;
        const uint32 prepared = admission.Prepare(geo, result);

        Check(result == UnloadAdmission::BlockedByDependents, "A2 有依赖时必须阻塞");
        Check(prepared == 1, "A2 依赖者计数必须为 1");
        Check(admission.Commit(geo, prepared) == UnloadAdmission::BlockedByDependents,
              "A2 重新校验后仍必须阻塞");
        Check(graph.GetStats().edge_count == 1, "A2 阻塞不得改变依赖集合");
        Check(f.geometries.IsAlive(geo.As<GeometryAssetTag>()),
              "A2 阻塞后资源必须仍然有效（身份/拥有关系不变）");

        // 解除最后一条依赖后可重试。
        Check(graph.Remove(tpl, geo, "assemble"), "A3 前置：解除依赖必须成功");
        Check(admission.CanRetryAfterRelease(geo), "A3 解除后必须报告可重试");
        Check(admission.Commit(geo, 0) == UnloadAdmission::Allowed,
              "A3 解除后重试必须允许");
    }

    // ── A4：准备与提交之间插入依赖 ───────────────────────────────────────
    void TestInsertionBetweenPrepareAndCommit()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        UnloadAdmission result;
        const uint32 prepared = admission.Prepare(geo, result);
        Check(result == UnloadAdmission::Allowed, "A4 准备时必须允许");

        // 准备之后又插入了一个依赖者。
        Check(graph.Add(tpl, geo), "A4 前置：必须能在准备后插入依赖");

        Check(admission.Commit(geo, prepared) == UnloadAdmission::Revalidated,
              "A4 依赖集合变化必须导致重新校验失败");
        Check(graph.DependentCount(geo) == 1, "A4 拒绝不得改动依赖集合");
        Check(f.geometries.IsAlive(geo.As<GeometryAssetTag>()),
              "A4 拒绝后资源必须仍然有效");
    }

    // ── A5：禁止清图绕过关闭 ─────────────────────────────────────────────
    void TestCloseBlockedByEdges()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        Check(graph.Add(tpl, geo), "A5 前置：登记依赖必须成功");
        Check(!admission.TryClose(), "A5 仍有依赖边时必须拒绝关闭");
        Check(!graph.IsClosed(), "A5 拒绝后图不得被关闭");
        Check(graph.GetStats().edge_count == 1, "A5 拒绝不得清空依赖");

        // 按准入顺序逐个卸载后，图空了才允许关闭。
        Check(graph.Remove(tpl, geo), "A5 前置：解除依赖必须成功");
        Check(admission.TryClose(), "A5 无依赖时必须允许关闭");
        Check(graph.IsClosed(), "A5 允许后必须已关闭");
    }

    // ── A7：字段租约拦住卸载，全部归还后才可重试 ────────────────────────
    void TestLeaseBlocksUnloadUntilReturned()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef other = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencyLease assemble;
        ResourceDependencyLease collide;
        Check(graph.Acquire(tpl, geo, "assemble", assemble), "A7 前置：依赖者一租约必须发放");
        Check(graph.Acquire(other, geo, "collide", collide), "A7 前置：依赖者二租约必须发放");

        UnloadAdmission result;
        const uint32 prepared = admission.Prepare(geo, result);

        Check(result == UnloadAdmission::BlockedByDependents, "A7 租约在场时必须阻塞卸载");
        Check(prepared == 2, "A7 依赖者计数必须为 2");

        // 租约撑着的边不是靠 Remove 能绕过去的。
        Check(!graph.Remove(tpl, geo, "assemble"), "A7 有租约的边不得被 Remove 摘掉");
        Check(admission.Commit(geo, prepared) == UnloadAdmission::BlockedByDependents,
              "A7 撤销失败后仍必须阻塞");
        Check(f.geometries.IsAlive(geo.As<GeometryAssetTag>()),
              "A7 阻塞期间资源必须仍然有效");

        Check(assemble.Release(), "A7 归还字段一");
        Check(admission.Commit(geo, 1) == UnloadAdmission::BlockedByDependents,
              "A7 还剩一条租约时仍不得放行");
        Check(!admission.CanRetryAfterRelease(geo), "A7 仍有依赖者时不得报告可重试");

        collide.Release();
        Check(admission.CanRetryAfterRelease(geo), "A7 全部归还后必须报告可重试");
        Check(admission.Commit(geo, 0) == UnloadAdmission::Allowed,
              "A7 全部归还后重试必须允许");
        Check(graph.GetStats().edge_count == 0, "A7 归还后不得残留依赖边");
        Check(graph.LiveLeaseCount() == 0, "A7 不得残留在世租约");
    }

    // ── A6：卸载顺序 ─────────────────────────────────────────────────────
    void TestUnloadOrder()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();     // 依赖者
        const ResourceRef geo = f.Geometry();     // 被依赖者
        const ResourceRef sub = f.Template();     // 链上更上层

        Check(graph.Add(tpl, geo), "A6 前置：模板→几何");
        Check(graph.Add(sub, tpl), "A6 前置：上层→模板");

        ValueArray<ResourceRef> order;
        const int count = admission.BuildUnloadOrder(order);

        Check(count == 3, "A6 顺序必须包含 3 个资源");
        Check(order.GetCount() == 3, "A6 输出数组必须收到 3 项");

        // 依赖者必须先于被依赖者出现。
        int idx_sub = -1, idx_tpl = -1, idx_geo = -1;
        for (int i = 0; i < order.GetCount(); ++i)
        {
            if (order[i] == sub) idx_sub = i;
            if (order[i] == tpl) idx_tpl = i;
            if (order[i] == geo) idx_geo = i;
        }

        Check(idx_sub >= 0 && idx_tpl >= 0 && idx_geo >= 0, "A6 三个资源都必须出现");
        Check(idx_sub < idx_tpl, "A6 上层必须早于模板卸载");
        Check(idx_tpl < idx_geo, "A6 模板必须早于几何卸载");
    }
    // ── A8：等量替换（摘 A 换 B，计数不变）必须被身份级复核拒绝 ──────────
    void TestEqualCountReplacement()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef a   = f.Template();
        const ResourceRef b   = f.Template();
        const ResourceRef geo = f.Geometry();

        Check(graph.Add(a, geo, "assemble"), "A8 前置：依赖者 A 登记必须成功");

        UnloadAdmission result;
        const ResourceDependencyGraph::DependencySet snapshot = admission.PrepareSet(geo, result);
        Check(result == UnloadAdmission::BlockedByDependents, "A8 准备时必须阻塞");
        Check(snapshot.valid && snapshot.count == 1, "A8 身份级快照必须记下 1 条依赖");

        const uint32 coarse = admission.Prepare(geo, result);
        Check(coarse == 1, "A8 粗粒度准备同样得到 1");

        Check(graph.Remove(a, geo, "assemble"), "A8 前置：摘掉 A 必须成功");
        Check(graph.Add(b, geo, "assemble"), "A8 前置：换上 B 必须成功");
        Check(graph.DependentCount(geo) == 1, "A8 替换后计数仍为 1（计数级复核看不出来）");

        Check(admission.Commit(geo, coarse) == UnloadAdmission::BlockedByDependents,
              "A8 粗粒度入口只报「仍有依赖」，识别不出依赖事实已换人");
        Check(admission.CommitSet(geo, snapshot) == UnloadAdmission::Revalidated,
              "A8 等量替换必须被身份级复核拒绝");
        Check(f.geometries.IsAlive(geo.As<GeometryAssetTag>()),
              "A8 拒绝后资源必须仍然有效");
    }

    // ── A9：强制清图不得绕过关闭准入（在世租约对象仍在）──────────────────
    void TestClearCannotBypassClose()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencyLease lease;
        Check(graph.Acquire(tpl, geo, "field", lease), "A9 前置：字段租约必须发放");

        graph.Clear();
        Check(graph.GetStats().edge_count == 0, "A9 前置：清图后边数必须为 0");
        Check(graph.GetStats().lease_held == 1, "A9 前置：在世租约对象必须仍被计数");

        Check(!admission.TryClose(), "A9 清图不得绕过关闭准入（在世租约仍在）");
        Check(!graph.IsClosed(), "A9 拒绝后图不得被关闭");
        Check(graph.GetStats().rejected_close_busy == 1, "A9 拒绝必须可归因");

        Check(!lease.Release(), "A9 边已被清掉，归还只能算陈旧归还");
        Check(graph.GetStats().stale_lease_releases == 1, "A9 陈旧归还必须可归因");
        Check(graph.GetStats().lease_held == 0, "A9 陈旧归还仍必须把在世租约计数减回");
        Check(admission.TryClose(), "A9 租约全部归还后才允许关闭");
        Check(graph.IsClosed(), "A9 允许后必须已关闭");
    }

    // ── A10：登记边准备与提交之间被依赖方失效，提交必须整批拒绝 ──────────
    void TestCommitWindowRevalidation()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencySpec spec;
        spec.dependency = geo;
        spec.reason     = "assemble";

        Check(graph.ReserveEdgesForRegistration(tpl, &spec, 1), "A10 前置：边预留必须成功");
        Check(graph.GetStats().edge_count == 0, "A10 预留不得产生边");

        f.geometries.InvalidateAll();
        Check(!f.geometries.IsAlive(geo.As<GeometryAssetTag>()),
              "A10 前置：窗口内被依赖方必须已失效");

        Check(graph.CommitEdgesForRegistration(tpl, &spec, 1) < 0,
              "A10 提交期必须复检端点存活，失效后整批拒绝");
        Check(graph.GetStats().edge_count == 0, "A10 拒绝不得残留边");
        Check(graph.GetStats().rejected_commit_revalidated == 1, "A10 提交期拒绝必须可归因");
        Check(graph.GetStats().total_added == 0, "A10 拒绝不得累加登记成功数");
    }

    // ── A11：同端点同 reason 撤销重建（边序号变了）也算集合变化 ──────────
    void TestEdgeIdentityChurnIsRevalidated()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        Check(graph.Add(tpl, geo, "assemble"), "A11 前置：登记必须成功");

        UnloadAdmission result;
        const ResourceDependencyGraph::DependencySet snapshot = admission.PrepareSet(geo, result);
        Check(snapshot.valid && snapshot.count == 1, "A11 快照必须记下 1 条依赖");

        Check(graph.Remove(tpl, geo, "assemble"), "A11 前置：撤销必须成功");
        Check(graph.Add(tpl, geo, "assemble"), "A11 前置：原样重建必须成功");
        Check(graph.DependentCount(geo) == 1, "A11 重建后条数与端点都没变");

        Check(admission.CommitSet(geo, snapshot) == UnloadAdmission::Revalidated,
              "A11 边序号已换，身份级复核必须拒绝");
    }

    // ── A12：身份级准入下解除最后一条依赖后可重试并允许 ──────────────────
    void TestIdentityRetryAfterLastRelease()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencyLease lease;
        Check(graph.Acquire(tpl, geo, "field", lease), "A12 前置：字段租约必须发放");

        UnloadAdmission result;
        const ResourceDependencyGraph::DependencySet snapshot = admission.PrepareSet(geo, result);
        Check(result == UnloadAdmission::BlockedByDependents, "A12 有租约时必须阻塞");

        Check(lease.Release(), "A12 归还必须命中在世边");

        Check(admission.CommitSet(geo, snapshot) == UnloadAdmission::Revalidated,
              "A12 窗口内集合变了，本次提交必须拒绝而不是放行");
        Check(f.geometries.IsAlive(geo.As<GeometryAssetTag>()), "A12 拒绝后身份必须不变");

        const ResourceDependencyGraph::DependencySet retry = admission.PrepareSet(geo, result);
        Check(result == UnloadAdmission::Allowed, "A12 解除最后一条依赖后必须可重试");
        Check(admission.CommitSet(geo, retry) == UnloadAdmission::Allowed,
              "A12 重试提交必须允许");
        Check(admission.CanRetryAfterRelease(geo), "A12 必须报告可重试");
    }

    // ── A13：卸载顺序必须真的可执行 ──────────────────────────────────────
    void TestUnloadOrderIsExecutable()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();
        const ResourceRef sub = f.Template();

        Check(graph.Add(tpl, geo), "A13 前置：模板→几何");
        Check(graph.Add(sub, tpl), "A13 前置：上层→模板");

        ValueArray<ResourceRef> order;
        Check(admission.BuildUnloadOrder(order) == 3, "A13 顺序必须给出 3 项");

        for (int i = 0; i < order.GetCount(); ++i)
        {
            UnloadAdmission result;
            admission.PrepareSet(order[i], result);
            Check(result == UnloadAdmission::Allowed,
                  "A13 按序卸载时每一步都必须已无依赖者");
            Check(graph.RemoveAllAsDependent(order[i]) >= 0,
                  "A13 摘掉本资源的出边必须成功");
        }

        Check(graph.GetStats().edge_count == 0, "A13 走完后不得残留边");
        Check(admission.TryClose(), "A13 走完后图必须可关闭");

        decltype(f.templates)::CloseBlockers tpl_blockers;
        Check(f.templates.TryClose(&graph, &tpl_blockers) == decltype(f.templates)::CloseResult::Closed,
              "A13 模板域必须能按准入关闭");

        decltype(f.geometries)::CloseBlockers geo_blockers;
        Check(f.geometries.TryClose(&graph, &geo_blockers) == decltype(f.geometries)::CloseResult::Closed,
              "A13 几何域必须能按准入关闭");
    }

    // ── A14：强制拆除必须可归因 ──────────────────────────────────────────
    void TestForcedTeardownIsAttributable()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        ResourceDependencyLease lease;
        Check(graph.Acquire(tpl, geo, "field", lease), "A14 前置：字段租约必须发放");
        Check(graph.GetStats().forced_teardown_leases == 0, "A14 未拆除时不得有归因");

        uint32 held = 0;
        Check(!graph.TryClearAdmitted(&held), "A14 准入式清空遇在世租约必须拒绝");
        Check(held == 1, "A14 拒绝必须报出在世租约条数");
        Check(graph.GetStats().edge_count == 1, "A14 拒绝后边必须原样保留");

        graph.Clear();
        Check(graph.GetStats().forced_teardown_leases == 1,
              "A14 强制清图必须归因被摘掉的在世租约");

        Check(!lease.Release(), "A14 边已不在，归还只能算陈旧归还");
        Check(graph.GetStats().stale_lease_releases == 1, "A14 陈旧归还必须可归因");

        graph.Close();
        Check(graph.GetStats().forced_teardown_leases == 1,
              "A14 已无在世边时再次强制关闭不得重复归因");
    }

    // ── A15：并发登记/撤销下快照必须原子（有界压力）──────────────────────
    class EdgeChurnThread : public hgl::Thread
    {
        ResourceDependencyGraph *graph;
        ResourceRef dependent;
        ResourceRef dependency;
        int rounds;

    public:

        int added   = 0;
        int removed = 0;

        EdgeChurnThread(ResourceDependencyGraph &g,
                        const ResourceRef a, const ResourceRef b, const int n)
            : graph(&g), dependent(a), dependency(b), rounds(n) {}

        bool Execute() override
        {
            for (int i = 0; i < rounds; ++i)
            {
                if (graph->Add(dependent, dependency, "churn"))
                    ++added;
                if (graph->Remove(dependent, dependency, "churn"))
                    ++removed;
            }

            return false;
        }
    };

    void TestSnapshotIsAtomicUnderChurn()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        const ResourceRef tpl = f.Template();
        const ResourceRef geo = f.Geometry();

        const int rounds = 20000;

        EdgeChurnThread worker(graph, tpl, geo, rounds);
        Check(worker.Start(), "A15 前置：并发登记线程必须启动");

        int torn = 0;
        int over = 0;

        for (int i = 0; i < rounds; ++i)
        {
            const ResourceDependencyGraph::DependencySet s = graph.SnapshotDependents(geo);

            // 条数为 0 时指纹必须也为 0：两者来自同一次持锁扫描。
            if (s.count == 0 && s.fingerprint != 0)
                ++torn;

            // 同一端点对任何瞬间最多一条边。
            if (s.count > 1)
                ++over;
        }

        Check(worker.Join(30.0), "A15 并发线程必须在限定时间内结束");
        Check(torn == 0, "A15 快照不得出现条数与指纹取自不同瞬间的撕裂读数");
        Check(over == 0, "A15 同一端点对在任何瞬间最多一条边");
        Check(worker.added == rounds, "A15 并发登记不得丢失");
        Check(worker.removed == rounds, "A15 并发撤销不得丢失");
        Check(graph.GetStats().total_added == static_cast<uint64>(rounds),
              "A15 登记成功数必须与并发轮数一致");
        Check(graph.GetStats().edge_count == 0, "A15 结束后不得残留边");
    }
    // ── A16：图先析构后准入必须 fail-closed，不得解引用悬空指针 ───────────
    void TestAdmissionRejectsDestroyedGraph()
    {
        Fixture f;
        const ResourceRef geo = f.Geometry();

        ResourceUnloadAdmission admission;

        {
            ResourceDependencyGraph graph;
            Check(admission.Bind(graph), "A16 前置：绑定图并取得寿命信标");

            UnloadAdmission alive_result = UnloadAdmission::InvalidTarget;
            const ResourceDependencyGraph::DependencySet alive =
                admission.PrepareSet(geo, alive_result);
            Check(alive_result == UnloadAdmission::Allowed && alive.valid,
                  "A16 前置：图在世时准入必须正常");
        }

        // 图已析构：信标里的指针被置空，所有入口必须拒绝而不是踩空。
        UnloadAdmission result = UnloadAdmission::Allowed;
        const ResourceDependencyGraph::DependencySet dead = admission.PrepareSet(geo, result);

        Check(result == UnloadAdmission::InvalidTarget, "A16 图析构后准备阶段必须拒绝");
        Check(!dead.valid, "A16 图析构后不得返回有效快照");
        Check(admission.Commit(geo, 0) == UnloadAdmission::InvalidTarget,
              "A16 图析构后提交必须拒绝");
        Check(admission.CommitSet(geo, dead) == UnloadAdmission::InvalidTarget,
              "A16 图析构后身份级提交必须拒绝");
        Check(!admission.CanRetryAfterRelease(geo), "A16 图析构后不得报告可重试");
        Check(!admission.TryClose(), "A16 图析构后不得假装可以关闭");

        ValueArray<ResourceRef> order;
        Check(admission.BuildUnloadOrder(order) == 0, "A16 图析构后不得给出卸载顺序");

        ResourceDependencyGraph other;
        Check(!admission.Bind(other), "A16 已绑定的准入不得改绑其他图");
    }
    // ── A17：绑定时信标分配失败必须 fail-closed，且故障解除后可重绑 ──────
    // 准入对象是管理器的成员，绑定失败后它没有寿命证明；此时任何准备/提交都必须
    // 拒绝，不能把「拿不到信标」当成「没有依赖者」。
    void TestAdmissionBindFailureIsClosed()
    {
        Fixture f;
        const ResourceRef geo = f.Geometry();

        ResourceDependencyGraph graph;

        // 只注入信标创建失败：其余分配点保持正常。
        graph.SetFaultInjectionForTesting(false, false, false, true);

        ResourceUnloadAdmission admission;
        Check(!admission.Bind(graph), "A17 信标分配失败时绑定必须返回 false");

        UnloadAdmission result = UnloadAdmission::Allowed;
        const ResourceDependencyGraph::DependencySet snapshot =
            admission.PrepareSet(geo, result);

        Check(result == UnloadAdmission::InvalidTarget,
              "A17 未取得寿命证明时准备阶段必须拒绝");
        Check(!snapshot.valid, "A17 未取得寿命证明时不得返回有效快照");
        Check(admission.Commit(geo, 0) == UnloadAdmission::InvalidTarget,
              "A17 未取得寿命证明时提交必须拒绝");
        Check(admission.CommitSet(geo, snapshot) == UnloadAdmission::InvalidTarget,
              "A17 未取得寿命证明时身份级提交必须拒绝");
        Check(!admission.CanRetryAfterRelease(geo),
              "A17 未取得寿命证明时不得报告可重试");
        Check(!admission.TryClose(), "A17 未取得寿命证明时不得假装可以关闭");

        // 故障解除后必须能重新绑定：失败不得把准入对象钉死。
        graph.SetFaultInjectionForTesting(false, false, false, false);
        Check(admission.Bind(graph), "A17 故障解除后必须可以重新绑定");

        UnloadAdmission alive_result = UnloadAdmission::InvalidTarget;
        const ResourceDependencyGraph::DependencySet alive =
            admission.PrepareSet(geo, alive_result);
        Check(alive_result == UnloadAdmission::Allowed && alive.valid,
              "A17 重绑后准入必须恢复正常");
    }

}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestUnloadAdmission"));

    TestAllowedWithoutDependents();
    TestBlockedThenRetry();
    TestInsertionBetweenPrepareAndCommit();
    TestCloseBlockedByEdges();
    TestLeaseBlocksUnloadUntilReturned();
    TestUnloadOrder();
    TestEqualCountReplacement();
    TestClearCannotBypassClose();
    TestCommitWindowRevalidation();
    TestEdgeIdentityChurnIsRevalidated();
    TestIdentityRetryAfterLastRelease();
    TestUnloadOrderIsExecutable();
    TestForcedTeardownIsAttributable();
    TestSnapshotIsAtomicUnderChurn();
    TestAdmissionRejectsDestroyedGraph();
    TestAdmissionBindFailureIsClosed();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestUnloadAdmission: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestUnloadAdmission: %d 项全部通过 ===", g_passed);
    return 0;
}
