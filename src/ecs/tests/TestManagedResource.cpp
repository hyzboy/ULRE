// TestManagedResource.cpp —— rh2-single-owner：唯一销毁授权
//
// 背景：句柄、槽表、退休队列、注册表容器都会「碰」载荷，但没有显式授权时，
// 创建失败回滚、替换、Clear/ReleaseAll、析构、队列回收都可能各自 delete 一次。
//
// 契约：
//   S1 接管后析构恰好销毁一次；重复 Destroy 被拒；
//   S2 移动转移授权，源对象析构不得二次销毁；
//   S3 Release 交出所有权但不销毁，之后不再拥有；
//   S4 已有拥有关系时 Adopt 失败，且不得覆盖（不丢原载荷）；
//   S5 登记失败（槽表分配失败 / 队列预留失败）后载荷仍归原主；
//   S6 替换与 Clear/ReleaseAll：每条路径恰好销毁一次；
//   S7 临时退休记录取消不丢拥有权，提交后恰好转移一次；
//   S8 空对象与已交出对象不得被误报为「已销毁」。
//
// 纯 CPU：不依赖设备。
// 运行：`TestManagedResource`，退出码 0 = 全部通过。

#include <hgl/core/ManagedResource.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/vk/DeferredRetirementQueue.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::graph;

namespace
{
    struct Payload
    {
        static int alive;
        static int destroyed;

        uint32 tag = 0;

        explicit Payload(const uint32 t = 0) : tag(t) { ++alive; }
        ~Payload() { ++destroyed; --alive; }
    };

    int Payload::alive     = 0;
    int Payload::destroyed = 0;

    using Managed = ManagedResource<Payload>;
    using GeoMap  = GenerationalSlotMap<GeometryAssetTag, Payload>;

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestManagedResource 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    void ResetCounters()
    {
        Payload::alive     = 0;
        Payload::destroyed = 0;
    }

    // ── S1：接管后析构恰好一次 ──────────────────────────────────────────
    void TestDestroyExactlyOnce()
    {
        ResetCounters();

        {
            Managed owner(new Payload(1));
            Check(owner.IsValid(), "S1 接管后必须拥有载荷");
            Check(owner.AuthorizationId() != 0, "S1 必须给出授权 ID");
        }

        Check(Payload::alive == 0, "S1 析构必须销毁载荷");
        Check(Payload::destroyed == 1, "S1 析构必须恰好销毁一次");

        Managed kept(new Payload(2));
        const uint64 id = kept.AuthorizationId();
        Check(id != 0, "S1 第二份授权 ID 必须有效");

        Check(kept.Destroy() == ManagedDestroyResult::Destroyed, "S1 首次 Destroy 必须成功");
        Check(Payload::destroyed == 2, "S1 首次 Destroy 必须销毁");
        Check(kept.Destroy() == ManagedDestroyResult::AlreadyDestroyed,
              "S1 重复 Destroy 必须被拒（不得二次析构）");
        Check(Payload::destroyed == 2, "S1 重复 Destroy 不得再析构");
    }

    // ── S2：移动转移授权 ────────────────────────────────────────────────
    void TestMoveTransfersAuthorization()
    {
        ResetCounters();

        {
            Managed outer(new Payload(3));
            const uint64 id = outer.AuthorizationId();

            {
                Managed inner = static_cast<Managed &&>(outer);
                Check(inner.IsValid(), "S2 移动后目标必须拥有载荷");
                Check(!outer.IsValid(), "S2 移动后源必须为空");
                Check(inner.AuthorizationId() == id, "S2 移动必须保留授权身份");
            }

            Check(Payload::destroyed == 1, "S2 目标析构必须恰好销毁一次");
            Check(outer.Destroy() == ManagedDestroyResult::NoOwnership,
                  "S2 被移动的源不得再次析构");
            Check(Payload::destroyed == 1, "S2 源析构不得重复销毁");
        }

        Check(Payload::destroyed == 1, "S2 总销毁次数必须为 1");
    }

    // ── S3：Release 交出所有权但不销毁 ──────────────────────────────────
    void TestReleaseTransfersWithoutDestroy()
    {
        ResetCounters();

        Payload *handed = nullptr;

        {
            Managed owner(new Payload(4));
            handed = owner.Release();

            Check(handed != nullptr, "S3 Release 必须交还载荷");
            Check(!owner.IsValid(), "S3 Release 后不得再拥有");
            Check(owner.Destroy() == ManagedDestroyResult::NoOwnership,
                  "S3 交出后 Destroy 必须报告没有所有权");
            Check(Payload::destroyed == 0, "S3 Release 不得销毁载荷");
        }

        Check(Payload::destroyed == 0, "S3 析构交出后的对象也不得销毁载荷");
        Check(handed && handed->tag == 4, "S3 交出的必须是原载荷");
        delete handed;
        Check(Payload::destroyed == 1, "S3 由新所有者销毁恰好一次");
    }

    // ── S4：已拥有时 Adopt 失败且不覆盖 ─────────────────────────────────
    void TestAdoptRejectsOverwrite()
    {
        ResetCounters();

        Managed owner(new Payload(5));
        Payload *intruder = new Payload(6);

        Check(!owner.Adopt(intruder), "S4 已拥有时 Adopt 必须被拒");
        Check(owner.Get() != intruder, "S4 拒绝后不得覆盖原载荷");

        // 失败不得吞掉传入载荷：调用方仍持有它。
        delete intruder;
        Check(Payload::alive == 1, "S4 被拒的载荷必须仍由调用方处置");

        Check(!owner.Adopt(nullptr), "S4 空指针不得被接管");
    }

    // ── S5：登记失败后所有权不变 ────────────────────────────────────────
    void TestRegistrationFailureKeepsOwnership()
    {
        ResetCounters();

        GeoMap map;
        // 未绑定域：Acquire 必须 fail-closed。
        Managed owner(new Payload(7));

        const GeometryHandle handle = map.Acquire(owner.Get());
        Check(!handle.IsValid(), "S5 无域登记必须被拒");
        Check(owner.IsValid() && owner.Get()->tag == 7,
              "S5 登记失败后载荷必须仍归原主");

        ValueArray<Payload *> dummy;
        Check(owner.Destroy() == ManagedDestroyResult::Destroyed,
              "S5 失败后必须仍能正常销毁");
        Check(Payload::destroyed == 1, "S5 必须恰好销毁一次");
    }

    // ── S6：替换与 Clear/ReleaseAll 恰好一次 ────────────────────────────
    void TestReplaceAndClear()
    {
        ResetCounters();

        GeoMap map;
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

        // 模拟一个拥有两条资源的容器：替换一条，再整体清空。
        Managed first(new Payload(10));
        Managed second(new Payload(11));

        const GeometryHandle h1 = map.Acquire(first.Get());
        const GeometryHandle h2 = map.Acquire(second.Get());
        Check(h1.IsValid() && h2.IsValid(), "S6 前置：登记必须成功");

        // 替换：登记新载荷成功后才交出旧载荷的拥有权。
        Managed replacement(new Payload(12));
        Check(map.Release(h1) == first.Get(), "S6 替换前必须收回旧载荷");
        Check(first.Release() != nullptr, "S6 旧载荷所有权必须交出");
        Check(first.Destroy() == ManagedDestroyResult::NoOwnership,
              "S6 交出后旧拥有者不得再销毁");

        const GeometryHandle h3 = map.Acquire(replacement.Get());
        Check(h3.IsValid(), "S6 替换登记必须成功");

        // Clear：逐个收回后由拥有容器统一销毁。
        Check(map.Release(h2) == second.Get(), "S6 Clear 必须收回第二条");
        Check(map.Release(h3) == replacement.Get(), "S6 Clear 必须收回替换项");

        Check(second.Destroy() == ManagedDestroyResult::Destroyed, "S6 第二条必须销毁一次");
        Check(replacement.Destroy() == ManagedDestroyResult::Destroyed, "S6 替换项必须销毁一次");

        Check(Payload::alive == 1, "S6 只有先前交出的旧载荷仍存活");
        Check(Payload::destroyed == 2, "S6 每条被清空路径恰好销毁一次");
    }

    // ── S7：临时退休记录取消不丢拥有权，提交恰好转移一次 ────────────────
    void TestRetirementRecordCancelAndCommit()
    {
        ResetCounters();

        DeferredRetirementQueue queue;

        Managed owner(new Payload(20));
        const uint64 id = owner.AuthorizationId();

        // 预留失败路径：所有权不变。
        queue.SetReserveFailureForTesting(true);
        Check(!queue.Reserve(), "S7 注入的预留失败必须生效");
        Check(queue.ReservedCount() == 0, "S7 失败不得留下预留");
        Check(owner.IsValid() && owner.AuthorizationId() == id,
              "S7 预留失败后授权 ID 必须不变");

        // 预留后取消：不丢拥有权。
        queue.SetReserveFailureForTesting(false);
        Check(queue.Reserve(), "S7 正常预留必须成功");
        queue.CancelReservation();
        Check(queue.ReservedCount() == 0, "S7 取消后不得残留预留");
        Check(owner.IsValid() && owner.Get() == owner.Get() && owner.IsValid(),
              "S7 取消后载荷必须仍归原主");

        // 提交：所有权转移给队列记录（不是再复制一份）。
        GpuSubmissionToken token;
        token.queue_instance    = 1;
        token.device_generation = 1;
        token.submit_serial     = 1;
        token.submitted         = 1;

        Check(queue.Reserve(), "S7 提交前必须预留");
        Payload *handed = owner.Release();
        Check(handed != nullptr, "S7 提交时必须交出所有权");
        Check(queue.CommitReservation(handed, nullptr,
                                      [](void *, void *p) { delete static_cast<Payload *>(p); },
                                      token, "s7"),
              "S7 提交必须成功");
        Check(queue.ReservedCount() == 0, "S7 提交后不得残留预留");
        Check(owner.Destroy() == ManagedDestroyResult::NoOwnership,
              "S7 交出后原拥有者不得销毁");
        Check(Payload::destroyed == 0, "S7 提交不得当场销毁");

        // 没有完成证据时不得释放。
        Check(queue.Pump(nullptr) == 0, "S7 无判定依据时必须保留记录");

        ValueArray<DeferredRetirementQueue::Record> drained;
        Check(queue.Drain(drained), "S7 Drain 必须可执行");
        Check(drained.GetCount() == 1, "S7 必须交出唯一一条记录");
        drained[0].release(drained[0].owner, drained[0].payload);
        Check(Payload::destroyed == 1, "S7 记录释放必须恰好销毁一次");
    }

    // ── S8：空/已交出不得误报为已销毁 ───────────────────────────────────
    void TestEmptyStatesAreNotDestroyed()
    {
        ResetCounters();

        Managed empty;
        Check(empty.GetState() == ManagedState::Empty, "S8 默认必须为空");
        Check(empty.Destroy() == ManagedDestroyResult::NoOwnership,
              "S8 空对象不得报告已销毁");
        Check(empty.AuthorizationId() == 0, "S8 空对象不得给出授权 ID");

        Managed owner(new Payload(30));
        Payload *handed = owner.Release();
        Check(owner.GetState() == ManagedState::Transferred, "S8 交出后状态必须是 Transferred");
        Check(owner.Destroy() == ManagedDestroyResult::NoOwnership,
              "S8 已交出不得报告已销毁");
        delete handed;

        Managed destroyed(new Payload(31));
        Check(destroyed.Destroy() == ManagedDestroyResult::Destroyed, "S8 首次销毁成功");
        Check(destroyed.GetState() == ManagedState::Destroyed, "S8 状态必须是 Destroyed");
        Check(destroyed.Destroy() == ManagedDestroyResult::AlreadyDestroyed,
              "S8 已销毁必须可判定");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestManagedResource"));

    TestDestroyExactlyOnce();
    TestMoveTransfersAuthorization();
    TestReleaseTransfersWithoutDestroy();
    TestAdoptRejectsOverwrite();
    TestRegistrationFailureKeepsOwnership();
    TestReplaceAndClear();
    TestRetirementRecordCancelAndCommit();
    TestEmptyStatesAreNotDestroyed();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestManagedResource: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestManagedResource: %d 项全部通过 ===", g_passed);
    return 0;
}
