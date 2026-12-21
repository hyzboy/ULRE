// TestRegistryCommit.cpp —— rh2-registry-commit
//
// 一次「创建并登记」包含多个可失败准备步骤。旧实现逐项调用，中途失败会留下
// 半个对象：名字已占、句柄已发、边已加。
//
// 契约：
//   T1 Prepare + Commit：名字解析到句柄，索引与槽表一致；
//   T2 重复名字在 Prepare 阶段拒绝，原条目与拥有关系不变；
//   T3 名字容量失败：不留名字、不占槽、载荷所有权不变；
//   T4 槽表容量失败：名字预留必须被回滚；
//   T5 Abort 后不留任何痕迹，可重新 Prepare；
//   T6 重复 Commit 被拒，不会产生第二份拥有关系；
//   T7 空名字 / 空载荷拒绝，且不改变状态；
//   T8 在途（pending）同名同样被拒，不会提交出第二个拥有者；
//   T9 提交阶段不分配：三个分配点全部注入失败后仍必须成功；
//   T10 无名登记路径：两阶段保证一致，不占名字索引；
//   T11 依赖边先预留（零边）后提交（一次接上全部）；
//   T12 边分配点失败：名字/槽/边全部回滚，恢复后可重来；
//   T13 被依赖方必须已身份级存活；
//   T14 拥有授权在准备阶段裁决（域关闭 ⇒ NotAdmitted）；
//   T15 准备与提交之间域被关闭：就地取消，不留残留；
//   T16 设备重建取消在途预留，之后不得提交。
//
// 纯 CPU：不依赖设备。
// 运行：`TestRegistryCommit`，退出码 0 = 全部通过。

#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ManagedResource.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

using namespace hgl;

namespace
{
    struct Payload
    {
        uint32 tag = 0;

        explicit Payload(const uint32 t = 0) : tag(t) {}
    };

    using Map       = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using Managed   = ManagedResource<Payload>;
    using Transaction = ResourceRegistryTransaction<GeometryAssetTag, Payload>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRegistryCommit 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    void Bind(Map &map)
    {
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
    }

    // ── T1：Prepare + Commit ─────────────────────────────────────────────
    void TestCommit()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(1));

        Check(tx.Prepare(map, names, "geo/a", owner.Get()) == RegistryPrepareResult::Ok,
              "T1 准备必须成功");
        Check(names.Count() == 0, "T1 Commit 前名字不得可见");

        const auto handle = tx.Commit();
        Check(handle.IsValid(), "T1 提交必须给出有效句柄");
        Check(tx.IsCommitted(), "T1 事务必须报告已提交");
        Check(names.Count() == 1, "T1 提交后名字必须可见");

        ResourceRef found;
        Check(names.Find("geo/a", found), "T1 名字必须可查");
        Check(ResourceRef::Of(handle) == found, "T1 名字必须指向同一身份");
        Check(map.IsAlive(handle), "T1 句柄必须可解析");
        Check(map.GetStats().live_count == 1, "T1 槽表存活数必须为 1");
    }

    // ── T2：重复名字 ─────────────────────────────────────────────────────
    void TestDuplicateNameRejected()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;

        Managed first(new Payload(1));
        Managed second(new Payload(2));

        Transaction a;
        Check(a.Prepare(map, names, "geo/dup", first.Get()) == RegistryPrepareResult::Ok,
              "T2 前置：第一次准备必须成功");
        const auto first_handle = a.Commit();
        Check(first_handle.IsValid(), "T2 前置：第一次提交必须成功");

        Transaction b;
        Check(b.Prepare(map, names, "geo/dup", second.Get())
                  == RegistryPrepareResult::DuplicateName,
              "T2 重复名字必须在准备阶段被拒");
        Check(names.Count() == 1, "T2 不得产生第二个名字");
        Check(map.GetStats().live_count == 1, "T2 不得产生第二个槽位");
        Check(second.IsValid(), "T2 被拒载荷的拥有权必须留在调用方");
        Check(map.IsAlive(first_handle), "T2 原条目必须不受影响");
    }

    // ── T3：名字容量失败 ─────────────────────────────────────────────────
    void TestNameCapacityFailure()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(3));

        names.SetCapacityFailureForTesting(true);
        Check(tx.Prepare(map, names, "geo/capacity", owner.Get())
                  == RegistryPrepareResult::NameCapacity,
              "T3 注入的名字容量失败必须生效");
        names.SetCapacityFailureForTesting(false);

        Check(names.Count() == 0, "T3 失败不得留下名字");
        Check(map.GetStats().live_count == 0, "T3 失败不得占用槽位");
        Check(owner.IsValid(), "T3 失败后载荷所有权必须不变");

        ResourceRef found;
        Check(!names.Find("geo/capacity", found), "T3 失败名字不得可查");
    }

    // ── T4：槽表容量失败 → 名字回滚 ──────────────────────────────────────
    void TestSlotCapacityFailureRollsBackName()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(4));

        // 注入空闲表预留失败：只影响准备阶段的容量预留。
        map.SetFaultInjectionForTesting(false, true, false);

        Check(tx.Prepare(map, names, "geo/slot", owner.Get())
                  == RegistryPrepareResult::SlotCapacity,
              "T4 注入的槽表容量失败必须生效");

        map.SetFaultInjectionForTesting(false, false, false);

        Check(names.Count() == 0, "T4 名字预留必须被回滚");
        Check(map.GetStats().live_count == 0, "T4 不得占用槽位");
        Check(owner.IsValid(), "T4 载荷所有权必须不变");

        ResourceRef found;
        Check(!names.Find("geo/slot", found), "T4 回滚后名字不得可查");
    }

    // ── T5：Abort 后无痕且可重新准备 ─────────────────────────────────────
    void TestAbortLeavesNothing()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(5));

        Check(tx.Prepare(map, names, "geo/abort", owner.Get()) == RegistryPrepareResult::Ok,
              "T5 前置：准备必须成功");
        tx.Abort();

        Check(names.Count() == 0, "T5 Abort 后不得留下名字");
        Check(map.GetStats().live_count == 0, "T5 Abort 后不得占用槽位");
        Check(!tx.IsCommitted(), "T5 Abort 后不得报告已提交");

        // 同一事务可重新准备。
        Check(tx.Prepare(map, names, "geo/abort", owner.Get()) == RegistryPrepareResult::Ok,
              "T5 可重新准备");
        Check(tx.Commit().IsValid(), "T5 重新提交必须成功");
    }

    // ── T6：重复 Commit ──────────────────────────────────────────────────
    void TestDuplicateCommitRejected()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(6));

        Check(tx.Prepare(map, names, "geo/twice", owner.Get()) == RegistryPrepareResult::Ok,
              "T6 前置：准备必须成功");
        Check(tx.Commit().IsValid(), "T6 首次提交必须成功");

        Check(!tx.Commit().IsValid(), "T6 重复提交必须被拒");
        Check(names.Count() == 1, "T6 重复提交不得产生第二个名字");
        Check(map.GetStats().live_count == 1, "T6 重复提交不得产生第二个槽位");
    }

    // ── T7：参数校验 ─────────────────────────────────────────────────────
    void TestInvalidArguments()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(7));

        Check(tx.Prepare(map, names, nullptr, owner.Get())
                  == RegistryPrepareResult::InvalidArgument,
              "T7 空名字必须被拒");
        Check(tx.Prepare(map, names, "", owner.Get())
                  == RegistryPrepareResult::InvalidArgument,
              "T7 空串名字必须被拒");
        Check(tx.Prepare(map, names, "geo/null", nullptr)
                  == RegistryPrepareResult::InvalidArgument,
              "T7 空载荷必须被拒");

        Check(names.Count() == 0, "T7 拒绝不得留下名字");
        Check(map.GetStats().live_count == 0, "T7 拒绝不得占用槽位");
    }

    // ── T8：pending 名字唯一 ─────────────────────────────────────────────
    //
    // 只查「已提交」的重名检查挡不住两笔在途事务：它们会各自拿到一个槽位，
    // 提交后同一个名字对应两个拥有者，而名字目录只记得住先提交的那个。
    void TestPendingNameUnique()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;

        Managed first(new Payload(8));
        Managed second(new Payload(9));

        Transaction a;
        Transaction b;

        Check(a.Prepare(map, names, "geo/pending", first.Get()) == RegistryPrepareResult::Ok,
              "T8 前置：首笔准备必须成功");
        Check(b.Prepare(map, names, "geo/pending", second.Get())
                  == RegistryPrepareResult::DuplicateName,
              "T8 pending 名字必须唯一：第二笔同名准备必须被拒");

        Check(a.Commit().IsValid(), "T8 首笔提交必须成功");
        Check(!b.Commit().IsValid(), "T8 被拒事务不得提交出第二个拥有者");
        Check(map.GetStats().live_count == 1, "T8 同名不得产生两个存活槽");
        Check(names.Count() == 1, "T8 名字只能有一条");
    }

    // ── T9：Commit 不分配 ────────────────────────────────────────────────
    //
    // 准备成功之后把名字/槽位/空闲表三个分配点全部注入失败：提交阶段若还需要
    // 分配，就一定会在这里失败。真正的两阶段登记必须把分配全部前移到 Prepare。
    void TestCommitDoesNotAllocate()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(10));

        Check(tx.Prepare(map, names, "geo/noalloc", owner.Get()) == RegistryPrepareResult::Ok,
              "T9 前置：准备必须成功");

        names.SetCapacityFailureForTesting(true);
        map.SetFaultInjectionForTesting(true, true, true);

        const auto handle = tx.Commit();
        Check(handle.IsValid(), "T9 提交不得分配：注入全部失败后仍必须成功");
        Check(map.IsAlive(handle), "T9 提交后的身份必须可解析");

        names.SetCapacityFailureForTesting(false);
        map.SetFaultInjectionForTesting(false, false, false);
    }

    // ── T10：无名登记路径 ────────────────────────────────────────────────
    //
    // 尚未确立命名策略的注册表走这条路：两阶段保证一致，只是不占名字索引。
    void TestUnnamedRegistration()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(11));

        Check(tx.PrepareUnnamed(map, owner.Get()) == RegistryPrepareResult::Ok,
              "T10 无名准备必须成功");
        Check(map.GetStats().reserved_count == 1, "T10 无名准备同样要真实占下预留槽");

        const auto handle = tx.Commit();
        Check(handle.IsValid(), "T10 无名提交必须成功");
        Check(map.IsAlive(handle), "T10 无名身份必须可解析");
        Check(names.Count() == 0, "T10 无名路径不得占用名字索引");
        Check(map.GetStats().reserved_count == 0, "T10 提交后不得留下预留槽");

        Transaction empty;
        Check(empty.PrepareUnnamed(map, nullptr) == RegistryPrepareResult::InvalidArgument,
              "T10 无名路径的空载荷必须被拒");

        Transaction no_graph;
        ResourceDependencySpec spec;
        Check(no_graph.PrepareUnnamed(map, owner.Get(), nullptr, &spec, 1)
                  == RegistryPrepareResult::InvalidArgument,
              "T10 给了依赖却没给图必须被拒");
    }

    // ── T11：依赖边先预留后提交 ──────────────────────────────────────────
    void TestEdgeReservation()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        ResourceDependencyGraph graph;
        Transaction tx;

        Managed dep_a(new Payload(20));
        Managed dep_b(new Payload(21));

        const auto ha = map.Acquire(dep_a.Get());
        const auto hb = map.Acquire(dep_b.Get());
        Check(ha.IsValid() && hb.IsValid(), "T11 前置：被依赖方必须已登记");

        ResourceDependencySpec specs[2];
        specs[0].dependency = ResourceRef::Of(ha);
        specs[0].reason     = "assemble";
        specs[1].dependency = ResourceRef::Of(hb);
        specs[1].reason     = "collision";

        Managed owner(new Payload(22));

        Check(tx.Prepare(map, names, "geo/edges", owner.Get(), &graph, specs, 2)
                  == RegistryPrepareResult::Ok,
              "T11 带依赖的准备必须成功");
        Check(graph.GetStats().edge_count == 0, "T11 准备阶段不得产生任何边");
        Check(names.Count() == 0, "T11 准备阶段名字不得可见");
        Check(map.GetStats().live_count == 2, "T11 准备阶段不得新增存活槽");
        Check(map.GetStats().reserved_count == 1, "T11 准备必须真实占下一个预留槽");

        const auto handle = tx.Commit();
        Check(handle.IsValid(), "T11 提交必须成功");
        Check(graph.GetStats().edge_count == 2, "T11 提交必须一次接上全部依赖边");
        Check(graph.HasDependents(ResourceRef::Of(ha)), "T11 第一条依赖必须生效");
        Check(graph.HasDependents(ResourceRef::Of(hb)), "T11 第二条依赖必须生效");
        Check(map.GetStats().reserved_count == 0, "T11 提交后不得留下预留槽");
    }

    // ── T12：边分配点失败 → 名字/槽/边全部回滚 ───────────────────────────
    void TestEdgeFailureRollsBackEverything()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        ResourceDependencyGraph graph;
        Transaction tx;

        Managed dep(new Payload(23));
        const auto hd = map.Acquire(dep.Get());

        ResourceDependencySpec specs[1];
        specs[0].dependency = ResourceRef::Of(hd);
        specs[0].reason     = "assemble";

        Managed owner(new Payload(24));

        graph.SetFaultInjectionForTesting(true, false, false, false, false);
        Check(tx.Prepare(map, names, "geo/edgefail", owner.Get(), &graph, specs, 1)
                  == RegistryPrepareResult::EdgeCapacity,
              "T12 注入的边容量失败必须生效");
        graph.SetFaultInjectionForTesting(false, false, false, false, false);

        Check(names.Count() == 0, "T12 名字预留必须被回滚");
        Check(map.GetStats().live_count == 1, "T12 不得新增存活槽");
        Check(map.GetStats().reserved_count == 0, "T12 槽位预留必须被回滚");
        Check(graph.GetStats().edge_count == 0, "T12 不得留下半条边");
        Check(owner.IsValid(), "T12 载荷所有权必须不变");

        ResourceRef found;
        Check(!names.Find("geo/edgefail", found), "T12 回滚后名字不得可查");

        Check(tx.Prepare(map, names, "geo/edgefail", owner.Get(), &graph, specs, 1)
                  == RegistryPrepareResult::Ok,
              "T12 恢复后必须可重新准备");
        Check(tx.Commit().IsValid(), "T12 重新提交必须成功");
    }

    // ── T13：被依赖方必须已存活 ──────────────────────────────────────────
    void TestDeadDependencyRejected()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        ResourceDependencyGraph graph;
        Transaction tx;

        Managed gone(new Payload(30));
        const auto dead = map.Acquire(gone.Get());
        map.Release(dead);

        ResourceDependencySpec specs[1];
        specs[0].dependency = ResourceRef::Of(dead);

        Managed owner(new Payload(31));

        Check(tx.Prepare(map, names, "geo/dead", owner.Get(), &graph, specs, 1)
                  == RegistryPrepareResult::EdgeCapacity,
              "T13 已失效的被依赖方必须在准备阶段被拒");
        Check(graph.GetStats().rejected_dead == 1, "T13 拒绝必须归因到端点已死");
        Check(map.GetStats().reserved_count == 0, "T13 槽位预留必须被回滚");
        Check(names.Count() == 0, "T13 名字预留必须被回滚");
        Check(graph.GetStats().edge_count == 0, "T13 不得留下边");
    }

    // ── T14：拥有授权在准备阶段裁决 ──────────────────────────────────────
    void TestPrepareTimeAdmission()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(40));

        GetResourceDomainRegistry().MarkClosed(map.GetDomain());

        Check(tx.Prepare(map, names, "geo/veto", owner.Get())
                  == RegistryPrepareResult::NotAdmitted,
              "T14 域已关闭必须在准备阶段否决");
        Check(names.Count() == 0, "T14 否决不得留下名字");
        Check(map.GetStats().reserved_count == 0, "T14 否决不得留下预留槽");
        Check(map.GetStats().live_count == 0, "T14 否决不得产生活跃身份");
    }

    // ── T15：准备与提交之间域被关闭 ──────────────────────────────────────
    void TestCommitLifecycleVeto()
    {
        Map map; Bind(map);
        ResourceNameDirectory names;
        Transaction tx;

        Managed owner(new Payload(50));

        Check(tx.Prepare(map, names, "geo/late", owner.Get()) == RegistryPrepareResult::Ok,
              "T15 前置：准备必须成功");
        Check(map.GetStats().reserved_count == 1, "T15 前置：必须已占下预留槽");

        GetResourceDomainRegistry().MarkClosed(map.GetDomain());

        Check(!tx.Commit().IsValid(), "T15 提交期域关闭必须否决");
        Check(map.GetStats().live_count == 0, "T15 否决不得产生活跃身份");
        Check(map.GetStats().reserved_count == 0, "T15 否决必须就地取消预留");
        Check(names.Count() == 0, "T15 否决不得留下名字");

        ResourceRef found;
        Check(!names.Find("geo/late", found), "T15 否决后名字不得可查");
    }

    // ── T16：设备重建取消在途预留 ────────────────────────────────────────
    void TestInvalidateAllCancelsReservation()
    {
        Map map; Bind(map);
        Transaction tx;

        Managed owner(new Payload(60));

        Check(tx.PrepareUnnamed(map, owner.Get()) == RegistryPrepareResult::Ok,
              "T16 前置：无名准备必须成功");
        Check(map.GetStats().reserved_count == 1, "T16 前置：必须已占下预留槽");

        map.InvalidateAll();

        Check(map.GetStats().reserved_count == 0, "T16 设备重建必须取消在途预留");
        Check(!tx.Commit().IsValid(), "T16 预留被取消后不得提交");
        Check(map.GetStats().live_count == 0, "T16 不得产生活跃身份");
        Check(owner.IsValid(), "T16 载荷所有权必须不变");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestRegistryCommit"));

    TestCommit();
    TestDuplicateNameRejected();
    TestNameCapacityFailure();
    TestSlotCapacityFailureRollsBackName();
    TestAbortLeavesNothing();
    TestDuplicateCommitRejected();
    TestInvalidArguments();
    TestPendingNameUnique();
    TestCommitDoesNotAllocate();
    TestUnnamedRegistration();
    TestEdgeReservation();
    TestEdgeFailureRollsBackEverything();
    TestDeadDependencyRejected();
    TestPrepareTimeAdmission();
    TestCommitLifecycleVeto();
    TestInvalidateAllCancelsReservation();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestRegistryCommit: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRegistryCommit: %d 项全部通过 ===", g_passed);
    return 0;
}
