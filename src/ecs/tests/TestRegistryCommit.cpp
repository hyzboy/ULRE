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
//   T7 空名字 / 空载荷拒绝，且不改变状态。
//
// 纯 CPU：不依赖设备。
// 运行：`TestRegistryCommit`，退出码 0 = 全部通过。

#include <hgl/core/ResourceRegistryTransaction.h>
#include <hgl/core/ManagedResource.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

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

    if (g_failed != 0)
    {
        GLogError(u8"=== TestRegistryCommit: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRegistryCommit: %d 项全部通过 ===", g_passed);
    return 0;
}
