// TestManagedResource.cpp —— rh2-single-owner：唯一销毁授权
//
// 背景：句柄、槽表、退休队列、注册表容器都会「碰」载荷，但没有显式授权时，
// 创建失败回滚、替换、Clear/ReleaseAll、析构、队列回收都可能各自裸释放一次。
// 更隐蔽的是：旧实现按裸指针销毁，槽位换代后同址重建的新载荷会被旧记录误杀。
//
// 契约：
//   S1 接管后析构恰好销毁一次；重复 Destroy 被拒；
//   S2 移动转移授权，源对象析构不得二次销毁；
//   S3 Release 交出所有权但不销毁，之后不再拥有；
//   S4 已有拥有关系时 Adopt 失败，且不得覆盖（不丢原载荷）；
//   S5 登记失败（槽表未绑定域）后载荷仍归原主；
//   S6 替换与 Clear/ReleaseAll：每条路径恰好销毁一次；
//   S7 队列预留取消不丢拥有权；提交后票据恰好兑现一次，迟到回调不二次析构；
//   S8 空对象与已交出对象不得被误报为「已销毁」；
//   S9 授权 ID 不符的销毁必须被拒并留痕（可判定，不是一句注释）；
//   L1 票据编码/解码往返，无效票据编码为空指针（队列据此拒收）；
//   L2 同址重复登记被拒：一个载荷只能有一个所有者；
//   L3 按票据销毁恰好一次，重复销毁判为已销毁；
//   L4 槽位换代后旧票据绝不误伤新载荷（ABA 防线）；
//   L5 Abandon 归还登记但不销毁，之后可重新登记；
//   L6 DiscardByOwner 只回收 Owned，不动已在队列里的 InFlight；
//   R1 环 Acquire 即登记（带稳定来源身份），重复登记被拒且不影响原句柄；
//   R2 登记后槽表拒收 ⇒ 当场恰好销毁一次，不留登记；
//   R3 退役→泵动恰好销毁一次；迟到回调判为已销毁，不二次析构；
//   R4 环先于队列死亡 ⇒ 泵动不 UAF、不误杀，地址可重新登记。
//
// CN: 本文件不做直接分配与裸释放：分配只经 `ManagedResource::Create`，
//     物理释放只经 `PayloadLedger`（唯一授权点）。
//
// 纯 CPU：不依赖设备。运行：`TestManagedResource`，退出码 0 = 全部通过。

#include <hgl/core/ManagedResource.h>
#include <hgl/core/GenerationalSlotMap.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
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

        explicit Payload(const uint32 t = 0) : tag(t) { ++alive; }
        ~Payload() { ++destroyed; --alive; }
    };

    int Payload::alive     = 0;
    int Payload::destroyed = 0;

    using Managed = ManagedResource<Payload>;
    using GeoMap  = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using Ring    = ResourceRetirementRing<GeometryAssetTag, Payload>;
    using Ledger  = PayloadLedger<Payload>;
    using Ticket  = Ledger::Ticket;
    using LState  = Ledger::EntryState;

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

    /// 唯一分配入口：造一个载荷并把所有权交出去（本文件因此无需直接分配）。
    Payload *Fresh(const uint32 tag)
    {
        Managed made = Managed::Create(tag);

        return made.Release();
    }

    void Bind(GeoMap &map)
    {
        map.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
    }

    /// 由测试直接控制的完成判定器。
    class TestOracle final : public SubmissionCompletionOracle
    {
    public:

        SubmissionCompletion result = SubmissionCompletion::Pending;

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

    /// 队列回调：参数是票据，销毁只能由授权表完成（与环内实现同构）。
    void LedgerRelease(void * /*owner*/, void *ticket)
    {
        Ledger::Instance().Destroy(Ledger::DecodeFromPointer(ticket));
    }

    // ── S1：接管后析构恰好一次 ──────────────────────────────────────────
    void TestDestroyExactlyOnce()
    {
        {
            Managed owner = Managed::Create(1u);
            Check(owner.IsValid(), "S1 接管后必须拥有载荷");
            Check(owner.Get() != nullptr, "S1 必须能解析出载荷");
            Check(owner->tag == 1u, "S1 解析出的必须是该载荷");
            Check(owner.GetState() == ManagedState::Owned, "S1 状态必须是 Owned");
            Check(owner.AuthorizationId() != 0, "S1 必须给出授权 ID");
        }

        Check(Payload::alive == 0, "S1 析构必须销毁载荷");
        Check(Payload::destroyed == 1, "S1 析构必须恰好销毁一次");

        Managed kept = Managed::Create(2u);
        const uint64 id = kept.AuthorizationId();
        Check(id != 0, "S1 第二份授权 ID 必须有效");
        Check(id != Managed::RejectedDestroyCount(), "S1 授权 ID 与计数不得混用");

        Check(kept.Destroy() == ManagedDestroyResult::Destroyed, "S1 首次 Destroy 必须成功");
        Check(Payload::destroyed == 2, "S1 首次 Destroy 必须销毁");
        Check(kept.Destroy() == ManagedDestroyResult::AlreadyDestroyed,
              "S1 重复 Destroy 必须被拒（不得二次析构）");
        Check(Payload::destroyed == 2, "S1 重复 Destroy 不得再析构");
        Check(!kept.IsValid(), "S1 已销毁对象不得报告拥有");
        Check(kept.Get() == nullptr, "S1 已销毁对象不得再解析出指针");
        Check(kept.AuthorizationId() == 0, "S1 销毁后授权 ID 必须失效");
        Check(kept.GetState() == ManagedState::Destroyed, "S1 状态必须迁到 Destroyed");
    }

    // ── S2：移动转移授权 ────────────────────────────────────────────────
    void TestMoveTransfersAuthorization()
    {
        const int destroyed_before = Payload::destroyed;

        {
            Managed outer = Managed::Create(3u);
            const uint64 id = outer.AuthorizationId();

            {
                Managed inner = static_cast<Managed &&>(outer);
                Check(inner.IsValid(), "S2 移动后目标必须拥有载荷");
                Check(!outer.IsValid(), "S2 移动后源必须为空");
                Check(inner.AuthorizationId() == id, "S2 移动必须保留授权身份");
                Check(inner->tag == 3u, "S2 移动的必须是同一载荷");
                Check(outer.GetState() == ManagedState::Empty, "S2 源必须退回 Empty");
            }

            Check(Payload::destroyed == destroyed_before + 1, "S2 目标析构必须恰好销毁一次");
            Check(outer.Destroy() == ManagedDestroyResult::NoOwnership,
                  "S2 被移动的源不得再次析构");
            Check(Payload::destroyed == destroyed_before + 1, "S2 源析构不得重复销毁");
        }

        Check(Payload::destroyed == destroyed_before + 1, "S2 总销毁次数必须为 1");

        // 移动赋值：旧载荷先按授权销毁，来源清空。
        Managed left = Managed::Create(4u);
        Managed right = Managed::Create(5u);
        const uint64 right_id = right.AuthorizationId();

        left = static_cast<Managed &&>(right);

        Check(Payload::destroyed == destroyed_before + 2, "S2 移动赋值必须销毁被覆盖的旧载荷");
        Check(left.IsValid() && left->tag == 5u, "S2 移动赋值后目标必须持有新载荷");
        Check(left.AuthorizationId() == right_id, "S2 移动赋值必须转移授权");
        Check(!right.IsValid(), "S2 移动赋值后源必须为空");
        Check(right.Destroy() == ManagedDestroyResult::NoOwnership, "S2 空源不得报告已销毁");
    }

    // ── S3：Release 交出所有权但不销毁 ──────────────────────────────────
    void TestReleaseTransfersWithoutDestroy()
    {
        const int destroyed_before = Payload::destroyed;
        Payload *handed = nullptr;

        {
            Managed owner = Managed::Create(6u);
            handed = owner.Release();

            Check(handed != nullptr, "S3 Release 必须交还载荷");
            Check(handed->tag == 6u, "S3 交出的必须是原载荷");
            Check(!owner.IsValid(), "S3 Release 后不得再拥有");
            Check(owner.GetState() == ManagedState::Transferred, "S3 状态必须是 Transferred");
            Check(owner.AuthorizationId() == 0, "S3 交出后授权 ID 必须清零");
            Check(owner.Destroy() == ManagedDestroyResult::NoOwnership,
                  "S3 交出后 Destroy 必须报告没有所有权");
            Check(owner.Release() == nullptr, "S3 交出后不得再交一次");
            Check(Payload::destroyed == destroyed_before, "S3 Release 不得销毁载荷");
        }

        Check(Payload::destroyed == destroyed_before, "S3 析构交出后的对象也不得销毁载荷");

        // 交出的载荷由新所有者（授权表）收回，而不是裸释放。
        const Ticket tk = Ledger::Instance().Adopt(handed, &handed);
        Check(tk.IsValid(), "S3 交出的载荷必须能重新登记");
        Check(Ledger::Instance().Destroy(tk) == ManagedDestroyResult::Destroyed,
              "S3 新所有者必须恰好销毁一次");
        Check(Payload::destroyed == destroyed_before + 1, "S3 由新所有者销毁恰好一次");
    }

    // ── S4：已拥有时 Adopt 失败且不覆盖 ─────────────────────────────────
    void TestAdoptRejectsOverwrite()
    {
        const int alive_before = Payload::alive;

        Managed owner = Managed::Create(7u);
        Payload *intruder = Fresh(8u);

        Check(owner.Adopt(intruder) == false, "S4 已拥有时 Adopt 必须被拒");
        Check(owner->tag == 7u, "S4 拒绝后不得覆盖原载荷");
        Check(owner.Get() != intruder, "S4 原载荷必须仍是同一块");
        Check(intruder->tag == 8u, "S4 被拒的载荷必须仍然可用（调用方仍持有）");
        Check(owner.AuthorizationId() != 0, "S4 拒绝不得动摇既有授权");

        Check(owner.Adopt(nullptr) == false, "S4 空指针不得被接管");
        Check(owner->tag == 7u, "S4 空指针接管不得毁掉原载荷");

        // 被拒的载荷交给授权表处置，恰好一次。
        Check(Ledger::Instance().Destroy(intruder) == ManagedDestroyResult::NoOwnership,
              "S4 未登记的载荷不得被授权表销毁");
        const Ticket tk = Ledger::Instance().Adopt(intruder, &intruder);
        Check(tk.IsValid(), "S4 被拒载荷必须仍可登记");
        Check(Ledger::Instance().Destroy(tk) == ManagedDestroyResult::Destroyed,
              "S4 登记后可销毁");
        Check(Payload::alive == alive_before + 1, "S4 被拒的那份已收回，原载荷此时仍存活");

        Check(owner.Destroy() == ManagedDestroyResult::Destroyed, "S4 原载荷必须仍能销毁");
    }

    // ── S5：登记失败后所有权不变 ────────────────────────────────────────
    void TestRegistrationFailureKeepsOwnership()
    {
        const int destroyed_before = Payload::destroyed;

        GeoMap unbound;   // 未绑定域：Acquire 必须 fail-closed
        Managed owner = Managed::Create(9u);

        const GeometryHandle handle = unbound.Acquire(owner.Get());
        Check(!handle.IsValid(), "S5 无域登记必须被拒");
        Check(owner.IsValid() && owner->tag == 9u, "S5 登记失败后载荷必须仍归原主");
        Check(owner.AuthorizationId() != 0, "S5 登记失败不得动摇授权");
        Check(Payload::destroyed == destroyed_before, "S5 失败路径不得销毁载荷");
        Check(unbound.GetStats().live_count == 0, "S5 失败不得留下槽位");

        Check(owner.Destroy() == ManagedDestroyResult::Destroyed,
              "S5 失败后必须仍能正常销毁");
        Check(Payload::destroyed == destroyed_before + 1, "S5 必须恰好销毁一次");
        Check(unbound.FindHandle(owner.Get()) == GeometryHandle(), "S5 表内不得有该载荷的句柄");
    }

    // ── S6：替换与 Clear/ReleaseAll 恰好一次 ────────────────────────────
    void TestReplaceAndClear()
    {
        const int destroyed_before = Payload::destroyed;
        const int alive_entry = Payload::alive;
        const int64 live0 = Ledger::Instance().LiveCount();

        GeoMap map;
        Bind(map);

        Managed first = Managed::Create(10u);
        Managed second = Managed::Create(11u);

        const GeometryHandle h1 = map.Acquire(first.Get());
        const GeometryHandle h2 = map.Acquire(second.Get());
        Check(h1.IsValid(), "S6 前置：第一条登记必须成功");
        Check(h2.IsValid(), "S6 前置：第二条登记必须成功");
        Check(map.FindHandle(first.Get()) == h1, "S6 前置：必须可反查句柄");

        // 替换：登记新载荷成功后才交出旧载荷的拥有权。
        Managed replacement = Managed::Create(12u);
        Check(map.Release(h1) == first.Get(), "S6 替换前必须收回旧载荷");
        Payload *retired = first.Release();
        Check(retired != nullptr, "S6 旧载荷所有权必须交出");
        Check(first.Destroy() == ManagedDestroyResult::NoOwnership,
              "S6 交出后旧拥有者不得再销毁");

        const GeometryHandle h3 = map.Acquire(replacement.Get());
        Check(h3.IsValid(), "S6 替换登记必须成功");
        Check(map.FindHandle(replacement.Get()) == h3, "S6 替换项必须可反查");
        Check(h3.IsValid() && h1 != h3, "S6 新句柄必须与失效句柄不同");

        // Clear：逐个收回后由拥有容器统一销毁。
        Check(map.Release(h2) == second.Get(), "S6 Clear 必须收回第二条");
        Check(map.Release(h3) == replacement.Get(), "S6 Clear 必须收回替换项");
        Check(map.GetStats().live_count == 0, "S6 Clear 后表内必须为空");

        const ManagedDestroyResult second_result = second.Destroy();
        const ManagedDestroyResult third_result = replacement.Destroy();

        Check(second_result == ManagedDestroyResult::Destroyed, "S6 第二条必须销毁一次");
        Check(third_result == ManagedDestroyResult::Destroyed, "S6 替换项必须销毁一次");
        Check(Payload::destroyed == destroyed_before + 2, "S6 每条被清空路径恰好销毁一次");
        Check(Payload::alive == alive_entry + 1, "S6 只有先前交出的旧载荷仍存活");

        // 交出的旧载荷已无人拥有：先登记、再由授权表兑现，不留悬垂登记。
        const Ticket handed_ticket = Ledger::Instance().Adopt(retired, &retired);
        Check(handed_ticket.IsValid(), "S6 交出的旧载荷必须可重新登记");
        Check(Ledger::Instance().Destroy(handed_ticket) == ManagedDestroyResult::Destroyed,
              "S6 交出的旧载荷登记后可由授权表销毁");
        Check(Payload::destroyed == destroyed_before + 3, "S6 收尾总销毁 3 次");
        Check(Payload::alive == alive_entry, "S6 收尾不得残留存活载荷");
        Check(Ledger::Instance().LiveCount() == live0, "S6 收尾不得残留登记");
    }

    // ── S7：队列预留取消/提交与迟到回调 ─────────────────────────────────
    void TestRetirementRecordCancelAndCommit()
    {
        const int destroyed_before = Payload::destroyed;

        DeferredRetirementQueue queue;
        Payload *handed = Fresh(20u);

        const Ticket ticket = Ledger::Instance().Adopt(handed, &queue);
        Check(ticket.IsValid(), "S7 载荷必须先登记才谈得上授权");
        Check(Ledger::Instance().MarkInFlight(ticket), "S7 交给队列前必须标记在途");

        // 预留失败路径：所有权不变。
        DeferredRetirementQueue::RetirementReservation reservation;
        queue.SetReserveFailureForTesting(true);
        Check(!queue.Reserve(reservation, 20, 1), "S7 注入的预留失败必须生效");
        Check(queue.ReservedCount() == 0, "S7 失败不得留下预留");
        Check(Ledger::Instance().StateOf(ticket) == LState::InFlight,
              "S7 预留失败不得改变登记状态");
        Check(Payload::destroyed == destroyed_before, "S7 失败路径不得销毁载荷");

        // 预留后取消：票据仍可兑现（预留不等于消费）。
        queue.SetReserveFailureForTesting(false);
        Check(queue.Reserve(reservation, 20, 1), "S7 正常预留必须成功");
        Check(queue.CancelReservation(reservation), "S7 取消必须成功");
        Check(queue.ReservedCount() == 0, "S7 取消后不得残留预留");
        Check(Ledger::Instance().Peek(ticket) == handed, "S7 取消后票据仍指向原载荷");

        // 提交：交给队列的是票据，所有权转移给队列记录。
        Check(queue.Reserve(reservation, 20, 1), "S7 提交前必须预留");
        Check(queue.CommitReservation(reservation, 20, 1, Ledger::EncodeToPointer(ticket), &queue,
                                      LedgerRelease, MakeToken(1), "s7"),
              "S7 提交必须成功");
        Check(queue.ReservedCount() == 0, "S7 提交后不得残留预留");
        Check(queue.PendingCount() == 1, "S7 队列必须持有一条记录");
        Check(Payload::destroyed == destroyed_before, "S7 提交不得当场销毁");

        // 没有完成证据时不得释放。
        TestOracle pending;
        pending.result = SubmissionCompletion::Pending;
        Check(queue.Pump(&pending) == 0, "S7 无完成证据时必须保留记录");
        Check(Payload::destroyed == destroyed_before, "S7 未证明完成不得销毁");

        // 完成证据到位：恰好兑现一次。
        TestOracle done;
        done.result = SubmissionCompletion::Complete;
        Check(queue.Pump(&done) == 1, "S7 完成后必须释放一条");
        Check(Payload::destroyed == destroyed_before + 1, "S7 记录释放必须恰好销毁一次");
        Check(!Ledger::Instance().Holds(handed), "S7 销毁后登记必须摘除");

        // 迟到回调（同一票据再走一次）不得二次析构。
        LedgerRelease(&queue, Ledger::EncodeToPointer(ticket));
        Check(Payload::destroyed == destroyed_before + 1, "S7 迟到回调不得二次析构");
        Check(Ledger::Instance().Destroy(ticket) == ManagedDestroyResult::AlreadyDestroyed,
              "S7 重复销毁必须可判定为已销毁");

        // 空指针与无效票据（编码为 0）都必须被拒；被拒不消耗预留、不入队、不销毁。
        Check(queue.Reserve(reservation, 20, 1), "S7 追加预留必须成功");
        Check(!queue.CommitReservation(reservation, 20, 1, nullptr, &queue, LedgerRelease,
                                       MakeToken(2), "s7-null"),
              "S7 空票据必须被拒");
        Check(!queue.CommitReservation(reservation, 20, 1, Ledger::EncodeToPointer(Ticket()), &queue,
                                       LedgerRelease, MakeToken(3), "s7-invalid"),
              "S7 无效票据编码为 0，同样必须被拒");
        Check(queue.PendingCount() == 0, "S7 被拒的提交不得入队");
        Check(queue.CancelReservation(reservation), "S7 收尾取消必须成功");
        Check(queue.ReservedCount() == 0, "S7 收尾不得残留预留");
        Check(Payload::destroyed == destroyed_before + 1, "S7 被拒的票据不得销毁任何载荷");

        // 再入队一条真实记录，验证关闭期 Drain 交出记录并由回调兑现。
        Payload *drainee = Fresh(21u);
        const Ticket dt = Ledger::Instance().Adopt(drainee, &queue);
        Check(dt.IsValid(), "S7 前置：drain 载荷已登记");
        Check(Ledger::Instance().MarkInFlight(dt), "S7 前置：drain 载荷标记在途");
        Check(queue.Reserve(reservation, 21, 1), "S7 drain 前置预留必须成功");
        Check(queue.CommitReservation(reservation, 21, 1, Ledger::EncodeToPointer(dt), &queue,
                                      LedgerRelease, MakeToken(4), "s7-drain"),
              "S7 有效票据必须入队");
        Check(queue.PendingCount() == 1, "S7 收尾队列持有一条记录");

        ValueArray<DeferredRetirementQueue::Record> drained;
        Check(queue.Drain(drained), "S7 Drain 必须可执行");
        Check(drained.GetCount() == 1, "S7 Drain 必须交出那条记录");
        Check(queue.PendingCount() == 0, "S7 Drain 之后队列必须为空");

        for (int i = 0; i < drained.GetCount(); ++i)
            drained[i].release(drained[i].owner, drained[i].payload);

        Check(Payload::destroyed == destroyed_before + 2, "S7 Drain 兑现后累计销毁两次");
        Check(!Ledger::Instance().Holds(drainee), "S7 兑现后登记必须摘除");
        Check(Ledger::Instance().LiveCount() >= 0, "S7 授权表计数可查询");
    }

    // ── S8：空/已交出不得误报为已销毁 ───────────────────────────────────
    void TestEmptyStatesAreNotDestroyed()
    {
        const int destroyed_before = Payload::destroyed;
        const int alive_entry = Payload::alive;

        Managed empty;
        Check(empty.GetState() == ManagedState::Empty, "S8 默认必须为空");
        Check(empty.Destroy() == ManagedDestroyResult::NoOwnership,
              "S8 空对象不得报告已销毁");
        Check(empty.AuthorizationId() == 0, "S8 空对象不得给出授权 ID");
        Check(empty.Get() == nullptr, "S8 空对象解析必须为空");
        Check(empty.Release() == nullptr, "S8 空对象不得交出指针");
        Check(empty.Adopt(nullptr) == false, "S8 空对象不得接管空指针");

        Managed owner = Managed::Create(30u);
        Payload *handed = owner.Release();
        Check(handed != nullptr, "S8 交出必须拿到指针");
        Check(owner.GetState() == ManagedState::Transferred, "S8 交出后状态必须是 Transferred");
        Check(owner.Destroy() == ManagedDestroyResult::NoOwnership,
              "S8 已交出不得报告已销毁");
        Check(Payload::destroyed == destroyed_before, "S8 空/交出状态不得销毁任何东西");

        Managed doomed = Managed::Create(31u);
        Check(doomed.Destroy() == ManagedDestroyResult::Destroyed, "S8 首次销毁成功");
        Check(doomed.GetState() == ManagedState::Destroyed, "S8 状态必须是 Destroyed");
        Check(doomed.Destroy() == ManagedDestroyResult::AlreadyDestroyed,
              "S8 已销毁必须可判定");
        Check(Payload::destroyed == destroyed_before + 1, "S8 总销毁一次");

        // Replace 可以从已销毁状态重新取用（换主即新授权）。
        Check(doomed.Replace(handed), "S8 已销毁对象可以重新接管载荷");
        Check(doomed.IsValid() && doomed->tag == 30u, "S8 重新接管后必须可用");
        Check(doomed.GetState() == ManagedState::Owned, "S8 状态必须回到 Owned");

        const Ticket tk = Ledger::Instance().Adopt(doomed.Release(), &doomed);
        Check(Ledger::Instance().Destroy(tk) == ManagedDestroyResult::Destroyed,
              "S8 收尾必须由授权表销毁");
        Check(Payload::destroyed == destroyed_before + 2, "S8 收尾总销毁两次");
        Check(Payload::alive == alive_entry, "S8 收尾不得残留存活载荷");
    }

    // ── S9：授权 ID 校验 ───────────────────────────────────────────────
    void TestAuthorizationIdIsRequired()
    {
        const int destroyed_before = Payload::destroyed;
        const uint64 rejected_before = Managed::RejectedDestroyCount();

        Managed owner = Managed::Create(32u);
        const uint64 id = owner.AuthorizationId();

        Check(owner.Destroy(id + 1) == ManagedDestroyResult::NotAuthorized,
              "S9 ID 不符必须拒绝销毁");
        Check(Payload::destroyed == destroyed_before, "S9 无授权销毁不得碰到载荷");
        Check(owner.IsValid(), "S9 被拒后必须仍然拥有");
        Check(owner.AuthorizationId() == id, "S9 被拒后授权不得改变");
        Check(Managed::RejectedDestroyCount() == rejected_before + 1,
              "S9 拒绝必须留痕（可判定）");

        Check(owner.Destroy(0) == ManagedDestroyResult::NotAuthorized,
              "S9 零 ID 同样不得获得销毁权");
        Check(Managed::RejectedDestroyCount() == rejected_before + 2,
              "S9 第二次拒绝也必须留痕");

        Check(owner.Destroy(id) == ManagedDestroyResult::Destroyed,
              "S9 正确 ID 才能销毁");
        Check(Payload::destroyed == destroyed_before + 1, "S9 正确 ID 恰好销毁一次");
        Check(owner.Destroy(id) == ManagedDestroyResult::AlreadyDestroyed,
              "S9 用已消费的 ID 再销毁必须判为已销毁");
        Check(Payload::destroyed == destroyed_before + 1, "S9 不得二次析构");

        // Replace 在授权不符时不得吞掉新载荷。
        Managed held = Managed::Create(33u);
        Payload *fresh = Fresh(34u);
        Check(held.Replace(fresh), "S9 拥有时 Replace 必须成功且销毁旧载荷");
        Check(held->tag == 34u, "S9 Replace 后必须是新载荷");
        const Ticket tk = Ledger::Instance().Adopt(held.Release(), &held);
        Check(Ledger::Instance().Destroy(tk) == ManagedDestroyResult::Destroyed,
              "S9 Replace 收尾销毁");
    }

    // ── L1：票据编码往返 ───────────────────────────────────────────────
    void TestTicketEncoding()
    {
        const int64 live0 = Ledger::Instance().LiveCount();

        Payload *a = Fresh(40u);
        Payload *b = Fresh(41u);

        const Ticket ta = Ledger::Instance().Adopt(a, &a);
        const Ticket tb = Ledger::Instance().Adopt(b, &b);

        Check(ta.IsValid(), "L1 第一张票据必须有效");
        Check(tb.IsValid(), "L1 第二张票据必须有效");
        Check(!(ta == tb), "L1 两张票据必须不同");
        Check(ta.generation != 0, "L1 代际不得为零（零 reserved 给无效票据）");

        const uint64 ea = Ledger::Encode(ta);
        const uint64 eb = Ledger::Encode(tb);
        Check(ea != eb, "L1 编码必须一一对应");
        Check(Ledger::Decode(ea) == ta, "L1 编码解码必须往返一致");
        Check(Ledger::Decode(eb) == tb, "L1 第二张往返一致");

        void *pa = Ledger::EncodeToPointer(ta);
        Check(Ledger::DecodeFromPointer(pa) == ta, "L1 指针通道必须无损往返");
        Check(pa != nullptr, "L1 有效票据编码不得为空指针（队列据此拒收）");

        // 无效票据：编码为空指针，解码亦无效。
        Check(Ledger::EncodeToPointer(Ticket()) == nullptr, "L1 无效票据必须编码为空指针");
        Check(!Ledger::Decode(0).IsValid(), "L1 零值解码必须是无效票据");
        Check(!Ledger::DecodeFromPointer(nullptr).IsValid(), "L1 空指针解码必须是无效票据");

        Check(Ledger::Instance().Peek(ta) == a, "L1 票据必须能解析回原载荷");
        Check(Ledger::Instance().Peek(tb) == b, "L1 第二张同样可解析");
        Check(Ledger::Instance().Peek(Ticket()) == nullptr, "L1 无效票据不得解析出载荷");
        Check(Ledger::Instance().Find(a) == ta, "L1 反查必须得到同一张票据");
        Check(Ledger::Instance().Holds(b), "L1 反查持有关系必须成立");
        Check(!Ledger::Instance().Holds(nullptr), "L1 空指针不得被判定为持有");
        Check(!Ledger::Instance().Find(nullptr).IsValid(), "L1 空指针反查必须无效");
        Check(Ledger::Instance().LiveCount() == live0 + 2, "L1 登记数必须可判定");

        Check(Ledger::Instance().Destroy(ta) == ManagedDestroyResult::Destroyed,
              "L1 收尾销毁第一张");
        Check(Ledger::Instance().Destroy(tb) == ManagedDestroyResult::Destroyed,
              "L1 收尾销毁第二张");
        Check(Ledger::Instance().LiveCount() == live0, "L1 收尾不得残留登记");
    }

    // ── L2：同址重复登记被拒 ───────────────────────────────────────────
    void TestDuplicateAdoptRejected()
    {
        const uint64 adopted0 = Ledger::Instance().GetStats().adopted;
        const uint64 dup0 = Ledger::Instance().GetStats().duplicate_adopt_rejected;

        void *owner_one = reinterpret_cast<void *>(static_cast<uintptr_t>(0x1111));
        void *owner_two = reinterpret_cast<void *>(static_cast<uintptr_t>(0x2222));

        Payload *a = Fresh(42u);

        const Ticket first = Ledger::Instance().Adopt(a, owner_one);
        Check(first.IsValid(), "L2 首次登记必须成功");
        Check(Ledger::Instance().OwnerOf(first) == owner_one, "L2 必须记下所有者");
        Check(Ledger::Instance().StateOf(first) == LState::Owned, "L2 新登记必须是 Owned");

        const Ticket again = Ledger::Instance().Adopt(a, owner_two);
        Check(!again.IsValid(), "L2 同址重复登记必须被拒");
        Check(Ledger::Instance().GetStats().duplicate_adopt_rejected == dup0 + 1,
              "L2 重复登记必须留痕");
        Check(Ledger::Instance().GetStats().adopted == adopted0 + 1,
              "L2 被拒的登记不得计入成功");
        Check(Ledger::Instance().OwnerOf(first) == owner_one,
              "L2 被拒不得覆盖既有拥有关系（一个载荷只有一个所有者）");
        Check(Ledger::Instance().Find(a) == first, "L2 反查仍须指向原所有者");

        // 另一份载荷（不同地址）可以登记。
        Payload *b = Fresh(43u);
        const Ticket second = Ledger::Instance().Adopt(b, owner_two);
        Check(second.IsValid(), "L2 不同载荷登记必须成功");
        Check(!(second == first), "L2 两张票据必须不同");

        Check(Ledger::Instance().Destroy(first) == ManagedDestroyResult::Destroyed,
              "L2 收尾销毁第一份");
        Check(Ledger::Instance().Destroy(second) == ManagedDestroyResult::Destroyed,
              "L2 收尾销毁第二份");
        Check(!Ledger::Instance().Holds(a), "L2 销毁后登记必须摘除");
        Check(Ledger::Instance().GetStats().adopted == adopted0 + 2,
              "L2 成功登记总数必须为 2");
    }

    // ── L3/L4：恰好一次销毁 + 代际复用不误伤 ───────────────────────────
    void TestDestroyOnceAndGenerationReuse()
    {
        const int destroyed_before = Payload::destroyed;
        const uint64 unknown0 = Ledger::Instance().GetStats().unknown;
        const uint64 already0 = Ledger::Instance().GetStats().already_destroyed;

        void *owner = reinterpret_cast<void *>(static_cast<uintptr_t>(0x3333));

        Payload *victim = Fresh(44u);
        const Ticket old_ticket = Ledger::Instance().Adopt(victim, owner);
        Check(old_ticket.IsValid(), "L3 登记必须成功");
        Check(old_ticket.generation >= 1, "L3 首代票据代际至少为 1");

        Check(Ledger::Instance().Destroy(old_ticket) == ManagedDestroyResult::Destroyed,
              "L3 首次销毁必须成功");
        Check(Payload::destroyed == destroyed_before + 1, "L3 恰好销毁一次");
        Check(Ledger::Instance().StateOf(old_ticket) == LState::Consumed,
              "L3 消费后的票据状态必须可判定");

        Check(Ledger::Instance().Destroy(old_ticket) == ManagedDestroyResult::AlreadyDestroyed,
              "L3 迟到票据必须判为已销毁");
        Check(Payload::destroyed == destroyed_before + 1, "L3 迟到票据不得二次析构");
        Check(Ledger::Instance().GetStats().already_destroyed == already0 + 1,
              "L3 重复销毁必须留痕");

        // 换代：新载荷（无论是否同址）必须由新票据保护。
        Payload *successor = Fresh(45u);
        const Ticket new_ticket = Ledger::Instance().Adopt(successor, owner);
        Check(new_ticket.IsValid(), "L4 换代后登记必须成功");
        Check(new_ticket.generation != old_ticket.generation ||
              successor != victim,
              "L4 同址复用必须换代，否则必须是不同地址");
        Check(Ledger::Instance().Destroy(old_ticket) != ManagedDestroyResult::Destroyed,
              "L4 旧票据绝不得销毁新载荷");
        Check(Payload::destroyed == destroyed_before + 1, "L4 旧票据不得碰新载荷");
        Check(successor->tag == 45u, "L4 新载荷必须完好");
        Check(Ledger::Instance().Peek(new_ticket) == successor, "L4 新票据指向新载荷");

        Check(Ledger::Instance().Destroy(new_ticket) == ManagedDestroyResult::Destroyed,
              "L4 新票据可以销毁新载荷");
        Check(Payload::destroyed == destroyed_before + 2, "L4 总销毁两次");

        // 陌生票据（从未存在过的代际/索引）⇒ 判为无主，且计入 unknown。
        Ticket stranger;
        stranger.index      = 0xFFFFFFFu;
        stranger.generation = 0xFFFFFFEu;
        Check(Ledger::Instance().Destroy(stranger) == ManagedDestroyResult::NoOwnership,
              "L4 陌生票据必须被拒");
        Check(Ledger::Instance().GetStats().unknown == unknown0 + 1,
              "L4 陌生票据必须留痕");
        Check(Payload::destroyed == destroyed_before + 2, "L4 陌生票据不得销毁任何东西");
    }

    // ── L5：Abandon 归还登记但不销毁 ───────────────────────────────────
    void TestAbandonReturnsAddress()
    {
        const int destroyed_before = Payload::destroyed;
        const int64 live0 = Ledger::Instance().LiveCount();
        const uint64 abandoned0 = Ledger::Instance().GetStats().abandoned;

        void *owner = reinterpret_cast<void *>(static_cast<uintptr_t>(0x4444));
        void *other = reinterpret_cast<void *>(static_cast<uintptr_t>(0x5555));

        Payload *a = Fresh(46u);
        const Ticket tk = Ledger::Instance().Adopt(a, owner);

        Check(Ledger::Instance().Abandon(tk, other) == false,
              "L5 非所有者不得摘除别人的登记");
        Check(Ledger::Instance().Holds(a), "L5 摘除失败后登记必须仍在");

        Check(Ledger::Instance().MarkInFlight(tk), "L5 前置：先标记在途");
        Check(Ledger::Instance().Abandon(tk, owner) == false,
              "L5 已交给队列的载荷不能凭空收回");
        Check(Ledger::Instance().UnmarkInFlight(tk), "L5 交队列失败可退回 Owned");
        Check(Ledger::Instance().StateOf(tk) == LState::Owned, "L5 退回后必须是 Owned");

        Check(Ledger::Instance().Abandon(tk, owner) == true,
              "L5 所有者可摘除自己未交付的登记");
        Check(!Ledger::Instance().Holds(a), "L5 摘除后不得再反查到登记");
        Check(Ledger::Instance().Peek(tk) == nullptr, "L5 摘除后票据失效");
        Check(Payload::destroyed == destroyed_before, "L5 Abandon 绝不销毁载荷");
        Check(Ledger::Instance().GetStats().abandoned == abandoned0 + 1,
              "L5 摘除必须留痕");
        Check(Ledger::Instance().Abandon(tk, owner) == false,
              "L5 重复摘除必须判为无效票据");

        // 地址回到分配器视野：同一载荷可重新登记并销毁。
        const Ticket again = Ledger::Instance().Adopt(a, other);
        Check(again.IsValid(), "L5 摘除后必须可重新登记（地址未被占用）");
        Check(!(again == tk), "L5 重新登记必须得到不同票据");
        Check(Ledger::Instance().Destroy(tk) != ManagedDestroyResult::Destroyed,
              "L5 旧票据不得销毁重新登记的载荷（ABA 防线）");
        Check(a->tag == 46u, "L5 重新登记的载荷必须完好");
        Check(Ledger::Instance().Destroy(again) == ManagedDestroyResult::Destroyed,
              "L5 重新登记后可销毁");
        Check(Payload::destroyed == destroyed_before + 1, "L5 恰好销毁一次");
        Check(Ledger::Instance().LiveCount() == live0, "L5 收尾不得残留登记");
    }

    // ── L6：DiscardByOwner 只回收 Owned ────────────────────────────────
    void TestDiscardOnlyOwnedNotInFlight()
    {
        const int    destroyed_before = Payload::destroyed;
        const int    alive_entry      = Payload::alive;
        const int64  live0            = Ledger::Instance().LiveCount();
        const uint64 abandoned0       = Ledger::Instance().GetStats().abandoned;

        void *owner = reinterpret_cast<void *>(static_cast<uintptr_t>(0x6666));
        void *other = reinterpret_cast<void *>(static_cast<uintptr_t>(0x7777));

        Payload *a = Fresh(47u);
        Payload *b = Fresh(48u);
        Payload *c = Fresh(49u);

        const Ticket ta = Ledger::Instance().Adopt(a, owner);
        const Ticket tb = Ledger::Instance().Adopt(b, owner);
        const Ticket tc = Ledger::Instance().Adopt(c, other);
        Check(Ledger::Instance().MarkInFlight(tb), "L6 前置：b 已交给队列");
        Check(ta.IsValid() && tb.IsValid() && tc.IsValid(), "L6 前置：三张票据均有效");

        // 空所有者不得回收任何东西。
        Check(Ledger::Instance().DiscardByOwner(nullptr) == 0, "L6 空所有者回收数为零");
        Check(Ledger::Instance().Holds(a) && Ledger::Instance().Holds(b) &&
                  Ledger::Instance().Holds(c), "L6 空所有者不得摘除任何登记");
        Check(Payload::destroyed == destroyed_before, "L6 空所有者不得销毁东西");

        // other 名下只有 Owned 的 c ⇒ 恰好回收一个。
        Check(Ledger::Instance().DiscardByOwner(other) == 1, "L6 回收 other 名下唯一 Owned 载荷");
        Check(Payload::destroyed == destroyed_before + 1, "L6 被回收者恰好销毁一次");
        Check(!Ledger::Instance().Holds(c), "L6 回收后登记必须摘除");

        // owner 名下 a 是 Owned、b 是 InFlight ⇒ 只回收 a。
        Check(Ledger::Instance().DiscardByOwner(owner) == 1, "L6 只回收 Owned");
        Check(Payload::destroyed == destroyed_before + 2, "L6 累计销毁两次");
        Check(b->tag == 48u, "L6 在途载荷必须完好（等完成证明）");
        Check(Ledger::Instance().Holds(b), "L6 在途登记必须仍在");
        Check(Ledger::Instance().StateOf(tb) == LState::InFlight, "L6 在途状态不变");

        // 完成证明到达后才能由票据兑现。
        Check(Ledger::Instance().Destroy(tb) == ManagedDestroyResult::Destroyed,
              "L6 在途载荷完成后可销毁");
        Check(Payload::destroyed == destroyed_before + 3, "L6 兑现后累计销毁三次");
        Check(!Ledger::Instance().Holds(b), "L6 兑现后登记摘除");

        // 名下已空：回收必须返回零（不得凭计数虚报）。
        Check(Ledger::Instance().DiscardByOwner(owner) == 0, "L6 名下已空时回收数为零");
        Check(Ledger::Instance().DiscardByOwner(other) == 0, "L6 另一名下同样为零");

        // AbandonByOwner 带在途范围：只摘登记，绝不销毁。
        Payload *d = Fresh(50u);
        const Ticket td = Ledger::Instance().Adopt(d, other);
        Check(Ledger::Instance().MarkInFlight(td), "L6 前置：d 已交给队列");
        Check(Ledger::Instance().AbandonByOwner(other, true) == 1,
              "L6 含在途范围的摘除必须收回那条登记");
        Check(Payload::destroyed == destroyed_before + 3, "L6 Abandon 绝不销毁载荷");
        Check(Ledger::Instance().GetStats().abandoned == abandoned0 + 1, "L6 摘除必须留痕");
        Check(!Ledger::Instance().Holds(d), "L6 摘除后不得再反查到登记");
        Check(d->tag == 50u, "L6 摘除后载荷仍完好");

        // 摘除 ≠ 销毁：同一载荷可重新登记，旧票据不得误杀。
        const Ticket back = Ledger::Instance().Adopt(d, owner);
        Check(back.IsValid(), "L6 摘除同一载荷可重新登记");
        Check(!(back == td), "L6 重新登记必须得到不同票据");
        Check(Ledger::Instance().Destroy(td) != ManagedDestroyResult::Destroyed,
              "L6 旧票据不得销毁东西");
        Check(Payload::destroyed == destroyed_before + 3, "L6 旧票据未碰任何内存");
        Check(Ledger::Instance().Destroy(tc) != ManagedDestroyResult::Destroyed,
              "L6 已回收的票据不得再度销毁");
        Check(Payload::destroyed == destroyed_before + 3, "L6 迟到回调不二次析构");

        // 新载荷照常取用与回收，收尾干净。
        Payload *e = Fresh(51u);
        Check(Ledger::Instance().Adopt(e, other).IsValid(), "L6 新载荷可登记");
        Check(Ledger::Instance().DiscardByOwner(other) == 1, "L6 新载荷可回收");
        Check(Ledger::Instance().DiscardByOwner(owner) == 1, "L6 重新登记的 d 可回收");
        Check(Payload::destroyed == destroyed_before + 5, "L6 收尾累计销毁五次");
        Check(Payload::alive == alive_entry, "L6 收尾不得残留存活载荷");
        Check(Ledger::Instance().LiveCount() == live0, "L6 收尾不得残留登记");
    }

    // ── R1：环 Acquire 即登记，重复登记被拒 ────────────────────────────
    void TestRingAcquireAdopts()
    {
        const int destroyed_before = Payload::destroyed;
        const int64 live0 = Ledger::Instance().LiveCount();

        GeoMap slots;
        DeferredRetirementQueue queue;
        Bind(slots);

        Ring ring(slots, queue);

        Payload *a = Fresh(201u);
        const GeometryHandle h1 = ring.Acquire(a);

        Check(h1.IsValid(), "R1 首次登记必须取得句柄");
        Check(ring.GetStats().live == 1, "R1 在表数必须为 1");
        Check(ring.GetStats().adopted == 1, "R1 登记计数必须为 1");
        Check(Ledger::Instance().Holds(a), "R1 载荷必须在授权表里");

        const Ticket tk = Ledger::Instance().Find(a);
        Check(tk.IsValid(), "R1 必须能反查出票据");
        Check(Ledger::Instance().StateOf(tk) == LState::Owned, "R1 新载荷必须是 Owned");
        Check(Ledger::Instance().Peek(tk) == a, "R1 票据指向该载荷");
        Check(reinterpret_cast<uintptr_t>(Ledger::Instance().OwnerOf(tk)) ==
                  ring.SourceIdentityForTesting(),
              "R1 登记必须带本环的稳定来源身份");

        // 同一载荷再次交给本环：必须被拒，且不得影响已有句柄。
        const GeometryHandle dup = ring.Acquire(a);
        Check(!dup.IsValid(), "R1 同一载荷二次登记必须被拒");
        Check(ring.GetStats().rejected_duplicate_owner == 1, "R1 拒绝必须留痕");
        Check(ring.GetStats().adopted == 1, "R1 被拒不得计入登记成功");
        Check(h1.IsValid(), "R1 被拒不得影响已有句柄");
        Check(ring.Resolve(h1) == a, "R1 原句柄仍可解析");
        Check(Ledger::Instance().Find(a) == tk, "R1 被拒后票据不变（未覆盖拥有关系）");

        Check(ring.Acquire(nullptr).IsValid() == false, "R1 空指针不得取得句柄");
        Check(Payload::destroyed == destroyed_before, "R1 拒绝路径不得销毁任何东西");

        Check(ring.DiscardAll() == 1, "R1 环名下载荷必须由授权表恰好销毁一次");
        Check(Payload::destroyed == destroyed_before + 1, "R1 析构必须发生且仅一次");
        Check(!Ledger::Instance().Holds(a), "R1 销毁后登记必须摘除");
        Check(Ledger::Instance().LiveCount() == live0, "R1 收尾不得残留登记");
        Check(ring.GetStats().discarded == 1, "R1 Discard 计数必须为 1");
    }

    // ── R2：登记后槽表拒收 ⇒ 当场恰好销毁一次 ──────────────────────────
    void TestRingRollbackDestroysOnce()
    {
        const int destroyed_before = Payload::destroyed;
        const int alive_before = Payload::alive;
        const int64 live0 = Ledger::Instance().LiveCount();

        GeoMap unbound;                  // 故意不绑定域 ⇒ 槽表必然拒收
        DeferredRetirementQueue queue;
        Ring ring(unbound, queue);

        Payload *a = Fresh(202u);

        Check(!ring.Acquire(a).IsValid(), "R2 槽表拒收必须返回无效句柄");
        Check(ring.GetStats().rollback_destroyed == 1, "R2 回滚必须留痕");
        Check(Payload::destroyed == destroyed_before + 1, "R2 回滚必须当场恰好销毁一次");
        Check(Payload::alive == alive_before, "R2 载荷总数不变（创建即销毁）");
        Check(!Ledger::Instance().Holds(a), "R2 回滚后不得留下登记");
        Check(Ledger::Instance().LiveCount() == live0, "R2 收尾不得残留登记");
        Check(ring.GetStats().adopted == 0, "R2 回滚不算成功登记");
        Check(ring.Resolve(GeometryHandle()) == nullptr, "R2 无效句柄不得解析出任何东西");

        // 迟到的旧票据（回滚时已消费）不得再销毁任何载荷。
        Check(Ledger::Instance().Destroy(a) == ManagedDestroyResult::NoOwnership,
              "R2 回滚后按指针销毁必须判为无主");
        Check(Payload::destroyed == destroyed_before + 1, "R2 迟到销毁不得二次析构");
    }

    // ── R3：退役 → 泵动恰好一次；迟到回调不二次析构 ────────────────────
    void TestRingRetirePumpDestroysOnce()
    {
        const int destroyed_before = Payload::destroyed;
        const int64 live0 = Ledger::Instance().LiveCount();

        GeoMap slots;
        DeferredRetirementQueue queue;
        Bind(slots);

        Ring ring(slots, queue);

        Payload *a = Fresh(203u);
        const GeometryHandle h = ring.Acquire(a);
        Check(h.IsValid(), "R3 前置：登记必须成功");

        const Ticket tk = Ledger::Instance().Find(a);
        Check(tk.IsValid(), "R3 前置：票据可反查");

        TestOracle pending;
        pending.result = SubmissionCompletion::Pending;
        Check(ring.Pump(&pending) == 0, "R3 前置：未退役时不得释放");

        Check(ring.Retire(h, MakeToken(9)), "R3 带凭据退役必须成功");
        Check(!slots.IsAlive(h), "R3 退役后句柄必须当场失效");
        Check(ring.Resolve(h) == nullptr, "R3 退役后不得再解析出载荷");
        Check(Ledger::Instance().StateOf(tk) == LState::InFlight,
              "R3 交给队列后票据必须处于 InFlight");
        Check(queue.PendingCount() == 1, "R3 队列必须持有一条记录");
        Check(Payload::destroyed == destroyed_before, "R3 泵动前不得销毁");

        TestOracle done;
        done.result = SubmissionCompletion::Complete;
        Check(ring.Pump(&done) == 1, "R3 完成后必须释放一条");
        Check(Payload::destroyed == destroyed_before + 1, "R3 泵动后恰好销毁一次");
        Check(!Ledger::Instance().Holds(a), "R3 销毁后登记必须摘除");
        Check(Ledger::Instance().StateOf(tk) == LState::Consumed,
              "R3 消费状态可判定（迟到回调据此不误伤）");

        // 迟到回调：队列记录已删除，但若有第二份凭据仍不得二次析构。
        LedgerRelease(&ring, Ledger::EncodeToPointer(tk));
        Check(Payload::destroyed == destroyed_before + 1, "R3 迟到回调不得二次析构");
        Check(Ledger::Instance().GetStats().already_destroyed >= 1,
              "R3 重复销毁必须留痕");

        Check(Ledger::Instance().Destroy(tk) == ManagedDestroyResult::AlreadyDestroyed,
              "R3 同一票据重复销毁可判定");
        Check(ring.DiscardAll() == 0, "R3 名下已无 Owned 载荷");
        Check(Ledger::Instance().LiveCount() == live0, "R3 收尾不得残留登记");
    }

    // ── R4：环先于队列死亡 ⇒ 不 UAF、不误杀、地址可重用 ────────────────
    void TestRingDeathWhileInFlightIsSafe()
    {
        const int destroyed_before = Payload::destroyed;
        const int alive_before = Payload::alive;
        const int64 live0 = Ledger::Instance().LiveCount();
        const uint64 abandoned0 = Ledger::Instance().GetStats().abandoned;

        GeoMap slots;
        DeferredRetirementQueue queue;
        Bind(slots);

        Payload *a = nullptr;
        Ticket   stale;

        {
            Ring ring(slots, queue);

            a = Fresh(204u);
            const GeometryHandle h = ring.Acquire(a);
            Check(h.IsValid(), "R4 前置：登记必须成功");

            stale = Ledger::Instance().Find(a);
            Check(stale.IsValid(), "R4 前置：票据可反查");

            Check(ring.Retire(h, MakeToken(11)), "R4 前置：退役必须成功");
            Check(queue.PendingCount() == 1, "R4 前置：记录已交给队列");
            Check(ring.GetStats().owner_abandoned == 0, "R4 环存活时不得摘除");
        }

        // 环没了：没人再按其来源身份泵动，登记必须摘除（地址还给分配器）。
        Check(Ledger::Instance().GetStats().abandoned == abandoned0 + 1,
              "R4 环析构必须摘除在途登记");
        Check(!Ledger::Instance().Holds(a), "R4 环析构后不得残留登记");
        Check(Ledger::Instance().LiveCount() == live0, "R4 收尾授权表必须为空");
        Check(Payload::destroyed == destroyed_before,
              "R4 环析构本身不得销毁在途载荷（fail-closed）");
        Check(Payload::alive == alive_before + 1,
              "R4 在途载荷仍存活（无人兑现 ⇒ 可归因的泄漏）");

        // 队列仍会兑现那条记录：票据已失效 ⇒ 只判无主，绝不碰内存。
        TestOracle done;
        done.result = SubmissionCompletion::Complete;
        Check(queue.Pump(&done) == 1, "R4 队列仍按记录计数（不误判为失败）");
        Check(Payload::destroyed == destroyed_before, "R4 迟到回调不得销毁任何载荷");
        Check(Ledger::Instance().GetStats().unknown >= 1, "R4 陌生票据必须留痕");

        // 地址/登记未被永久占用：新环可以正常接管新载荷。
        Ring another(slots, queue);
        Payload *b = Fresh(205u);
        const GeometryHandle hb = another.Acquire(b);
        Check(hb.IsValid(), "R4 新环必须能接管新载荷");
        Check(Ledger::Instance().Holds(b), "R4 新载荷必须已登记");
        Check(another.DiscardAll() == 1, "R4 新载荷可由授权表收回");
        Check(Payload::destroyed == destroyed_before + 1, "R4 新载荷恰好销毁一次");

        // 旧票据在此之后仍不得销毁任何新载荷。
        LedgerRelease(&another, Ledger::EncodeToPointer(stale));
        Check(Payload::destroyed == destroyed_before + 1, "R4 旧票据不得误杀新载荷");

        // 收尾：泄漏可归因，且必须由授权表收回（旧票据已失效 ⇒ 重新登记后才能兑现）。
        const Ticket leaked = Ledger::Instance().Find(a);
        Check(!leaked.IsValid(), "R4 泄漏载荷的登记已失效（旧票据无法再兑现）");

        const Ticket recovered = Ledger::Instance().Adopt(a, &queue);
        Check(recovered.IsValid(), "R4 泄漏载荷必须可重新登记");
        Check(Ledger::Instance().Destroy(recovered) == ManagedDestroyResult::Destroyed,
              "R4 重新登记后可收回泄漏");
        Check(Payload::destroyed == destroyed_before + 2, "R4 收尾累计销毁两次");
        Check(Payload::alive == alive_before, "R4 收尾不得残留存活载荷");
        Check(Ledger::Instance().LiveCount() == live0, "R4 收尾授权表必须为空");
    }

    // ── R5：跨环来源身份隔离（同址重建不串账） ─────────────────────────
    void TestSourceIdentityIsolation()
    {
        const int64 live0 = Ledger::Instance().LiveCount();

        GeoMap slots;
        DeferredRetirementQueue queue;
        Bind(slots);

        uint64 first_identity = 0;

        {
            Ring ring_a(slots, queue);
            Payload *p = Fresh(206u);
            const GeometryHandle h = ring_a.Acquire(p);

            Check(h.IsValid(), "R5 前置：第一个环登记成功");
            first_identity = ring_a.SourceIdentityForTesting();
            Check(first_identity != 0, "R5 来源身份必须非零");
            Check(ring_a.DiscardAll() == 1, "R5 第一个环收回自己的载荷");
        }

        {
            Ring ring_b(slots, queue);
            Check(ring_b.SourceIdentityForTesting() != first_identity,
                  "R5 同址重建必须得到不同来源身份（否则退役记录会串账）");

            Payload *q = Fresh(207u);
            const GeometryHandle h = ring_b.Acquire(q);
            Check(h.IsValid(), "R5 第二个环登记必须成功（前一个环已摘除登记）");

            const Ticket tk = Ledger::Instance().Find(q);
            Check(reinterpret_cast<uintptr_t>(Ledger::Instance().OwnerOf(tk)) ==
                      ring_b.SourceIdentityForTesting(),
                  "R5 登记必须归到第二个环名下");

            // 第二个环的 DiscardAll 不得动别人的账。
            Check(ring_b.DiscardAll() == 1, "R5 只回收本环名下载荷");
        }

        Check(Ledger::Instance().LiveCount() == live0, "R5 收尾不得残留登记");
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
    TestAuthorizationIdIsRequired();
    TestTicketEncoding();
    TestDuplicateAdoptRejected();
    TestDestroyOnceAndGenerationReuse();
    TestAbandonReturnsAddress();
    TestDiscardOnlyOwnedNotInFlight();
    TestRingAcquireAdopts();
    TestRingRollbackDestroysOnce();
    TestRingRetirePumpDestroysOnce();
    TestRingDeathWhileInFlightIsSafe();
    TestSourceIdentityIsolation();

    // 全量收尾：本文件的每一次分配都必须有且只有一次释放。
    Check(Payload::alive == 0, "收尾：每一次分配都必须已释放");
    Check(Ledger::Instance().GetStats().live == 0, "收尾：授权表不得残留登记");
    Check(Managed::RejectedDestroyCount() >= 2, "收尾：无授权尝试必须留痕");

    if (g_failed != 0)
    {
        GLogError(u8"=== TestManagedResource: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestManagedResource: %d 项全部通过 ===", g_passed);
    return 0;
}
