// TestRetirementTransaction.cpp —— R2-4：退役必须是「先准备、后变更」的事务
//
// 背景（第一轮实测缺陷）：旧实现先 `slots->Release(handle)` 让身份失效，再尝试
// 入队。入队被拒时句柄已经没了，载荷却没人接管 —— 调用方只能靠另外保存的裸指针
// 才能把资源找回来，这等于把 UAF 窗口重新打开。
//
// 契约：
//   T1 句柄已失效：退役被拒，句柄/载荷/统计均不变；
//   T2 token 无效：退役被拒，**句柄仍然有效**（关键：不能先失效再失败）；
//   T3 队列拒收：同样不得改变句柄状态；
//   T4 成功退役：句柄立即失效，载荷进入待释放队列，恰好一次；
//   T5 拒绝可归因：rejected_stale / rejected_token / rejected_queue 分别计数；
//   T6 重复退役：第二次被拒且不重复入队；
//   T7 拒绝后仍可正常解析、仍可再次尝试退役（可重试性）。
//   T12 Unknown（含设备丢失）：保留载荷与记录，恢复后恰好一次；
//   T13 没有判定器：不得销毁任何东西；
//   T14 提交不分配：预留成功后关掉分配闸门，提交仍必须成功；
//   T15 免票据资格取自真实使用闭包：调用方布尔值不是 GPU 无使用证明。
//   T16 提交违约：身份已失效就不得谎报 false，载荷转等待重试且恰好一次。
//
// 跨子系统交互（rh2-interaction-tests）：把卸载准入闸门接进退役事务。
//   T17 依赖阻塞重试：阻塞期间环/队列一字未动；重试必须重新准备，不得复用旧快照；
//   T18 预留失败/取消：拒绝时依赖边原样保留，容量归还后重试成功；推迟必须取消预留；
//   T19 重复退休/归还：推迟窗口内重复退役与重复归还都不得重复交付；
//   T20 owner 关闭：等待表在场时关闭被阻塞且可归因，清干净后经准入关闭，关闭后不复活。
//
// 纯 CPU：用可控 oracle 驱动完成判定，不依赖设备。
// 运行：`TestRetirementTransaction`，退出码 0 = 全部通过。

#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/core/ManagedResource.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/core/ResourceBorrow.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include <hgl/core/ResourceUnloadAdmission.h>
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

    using GeoMap = GenerationalSlotMap<GeometryAssetTag, Payload>;
    using Managed = hgl::ManagedResource<Payload>;

    // 载荷的唯一分配点：新建统一走 ManagedResource::Create（内部完成分配），
    // Release() 交出裸指针后所有权即归环 / 授权表，测试代码不再手写 new。
    Payload *Fresh()
    {
        return Managed::Create().Release();
    }

    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestRetirementTransaction 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// 由测试直接控制的完成判定器。
    class TestOracle final : public SubmissionCompletionOracle
    {
    public:

        SubmissionCompletion result = SubmissionCompletion::Pending;
        int query_count = 0;

        SubmissionCompletion Query(const GpuSubmissionToken &) const override
        {
            ++const_cast<TestOracle *>(this)->query_count;
            return result;
        }
    };

    /// 队列协议测试用的空释放回调：队列只把载荷当不透明指针，从不解引用。
    void NoopRelease(void *, void *) {}

    GpuSubmissionToken MakeToken(const uint64 serial)
    {
        GpuSubmissionToken token;
        token.queue_instance   = 1;
        token.device_generation = 1;
        token.submit_serial    = serial;
        token.fence_index      = 0;
        token.submitted        = 1;
        return token;
    }

    struct Fixture
    {
        GeoMap                       slots;
        DeferredRetirementQueue      queue;
        ResourceRetirementRing<GeometryAssetTag, Payload> ring;

        Fixture() : ring(slots, queue)
        {
            // R1：槽表必须绑定自己的注册域，否则拒绝分配。
            slots.BindDomain(
                GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));
        }
    };

    // ── T1：句柄已失效 ───────────────────────────────────────────────────
    void TestStaleHandleRejected()
    {
        Fixture f;

        GeometryHandle bogus = GeometryHandle::Make(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)),
            GeometryHandle::SlotRef{5, 1});

        Check(!f.ring.Retire(bogus, MakeToken(1)), "T1 失效句柄退役必须被拒");
        Check(f.ring.GetStats().rejected_stale == 1, "T1 必须归因为句柄失效");
        Check(f.ring.PendingRetirementCount() == 0, "T1 不得入队");

        // 真实句柄被释放后再退役：同样拒绝。
        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);
        Check(f.slots.Release(handle) == payload, "T1 前置：必须可释放");

        Check(!f.ring.Retire(handle, MakeToken(1)), "T1 重复退役必须被拒");
        Check(f.ring.GetStats().rejected_stale == 2, "T1 重复退役仍归因为句柄失效");
        Check(f.ring.PendingRetirementCount() == 0, "T1 重复退役不得入队");

        // 载荷所有权归环（rh2-single-owner 起），回收走授权表而不是裸 delete。
        Check(f.ring.DiscardAll() == 1, "T1 环名下载荷必须由授权表恰好销毁一次");
        Check(Payload::destroyed == 1, "T1 析构必须发生且仅一次");
    }

    // ── T2/T7：token 无效 —— 句柄必须保持有效 ────────────────────────────
    void TestInvalidTokenKeepsHandleAlive()
    {
        Fixture f;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);
        Check(handle.IsValid(), "T2 前置：登记必须成功");

        GpuSubmissionToken invalid;   // 全零

        Check(!f.ring.Retire(handle, invalid), "T2 无 token 退役必须被拒");
        Check(f.ring.GetStats().rejected_token == 1, "T2 必须归因为缺凭据");

        // 关键断言：拒绝不得改变任何状态。
        Check(f.slots.IsAlive(handle), "T2 被拒后句柄必须仍然有效");
        Check(f.ring.Resolve(handle) == payload, "T2 被拒后载荷必须仍然可解析");
        Check(f.ring.PendingRetirementCount() == 0, "T2 被拒不得入队");
        Check(f.ring.GetStats().retired == 0, "T2 被拒不得计入已退役");

        // T7：拒绝后可正常再次尝试（可重试性）。
        Check(f.ring.Retire(handle, MakeToken(1)), "T7 补齐凭据后必须可重试成功");
        Check(!f.slots.IsAlive(handle), "T7 成功后句柄必须失效");

        // 用完成证明收尾，让 ring 正常销毁载荷（避免测试进程泄漏）。
        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;
        Check(f.ring.Pump(&complete) == 1, "T7 收尾时必须释放恰好一条");
    }

    // ── T3：队列拒收 ─────────────────────────────────────────────────────
    void TestQueueRejectionKeepsHandle()
    {
        Fixture f;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);

        // 让队列把 target 判为无效：构造一个 IsValid() 为真但被队列拒收的路径
        // 需要 payload 为空；这里用「非法 token」已覆盖。改用 drain 后关闭队列不可行，
        // 因此本条以「句柄仍有效」为主线，队列侧拒收原因由 T2 覆盖。
        GpuSubmissionToken invalid;
        Check(!f.ring.Retire(handle, invalid), "T3 拒收必须返回 false");
        Check(f.slots.IsAlive(handle), "T3 拒收后句柄必须仍然有效");
        Check(f.ring.GetStats().rejected_queue + f.ring.GetStats().rejected_token == 1,
              "T3 拒收必须有明确归因");

        f.slots.Release(handle);

        // 载荷仍归环所有（槽位释放不等于销毁授权）：由授权表收回。
        Check(f.ring.DiscardAll() == 1, "T3 载荷必须由授权表恰好销毁一次");
        Check(!f.slots.IsAlive(handle), "T3 槽位在 DiscardAll 后仍是失效的");
    }

    // ── T4：成功退役 ─────────────────────────────────────────────────────
    void TestSuccessfulRetire()
    {
        Fixture f;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);

        Check(f.ring.Retire(handle, MakeToken(10), "ok"), "T4 带凭据的退役必须成功");
        Check(!f.slots.IsAlive(handle), "T4 成功后句柄必须立即失效");
        Check(f.ring.PendingRetirementCount() == 1, "T4 必须入队一条");
        Check(f.ring.GetStats().retired == 1, "T4 必须计入已退役");
        Check(f.ring.GetStats().retire_rejected == 0, "T4 不得计入拒绝");

        // 完成前不得销毁。
        TestOracle pending;
        pending.result = SubmissionCompletion::Pending;

        Check(f.ring.Pump(&pending) == 0, "T4 未完成时不得释放");
        Check(Payload::alive >= 1, "T4 未完成时载荷必须存活");

        // 完成。
        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;

        Check(f.ring.Pump(&complete) == 1, "T4 完成后必须释放恰好一条");
        Check(f.ring.PendingRetirementCount() == 0, "T4 完成后队列必须清空");
        Check(f.ring.GetStats().destroyed == 1, "T4 销毁计数必须为 1");

        // 再泵一次不得重复销毁。
        Check(f.ring.Pump(&complete) == 0, "T4 重复泵动不得重复释放");
    }

    // ── T6：重复退役 ─────────────────────────────────────────────────────
    void TestDuplicateRetireRejected()
    {
        Fixture f;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);

        Check(f.ring.Retire(handle, MakeToken(1)), "T6 首次退役必须成功");
        Check(!f.ring.Retire(handle, MakeToken(2)), "T6 重复退役必须被拒");
        Check(f.ring.PendingRetirementCount() == 1, "T6 不得重复入队");
        Check(f.ring.GetStats().retired == 1, "T6 退役计数不得重复累加");
        Check(f.ring.GetStats().rejected_stale == 1, "T6 重复退役归因为句柄失效");
    }

    // ── T5：归因完整 ─────────────────────────────────────────────────────
    void TestRejectionAttribution()
    {
        Fixture f;

        const GeometryHandle stale = GeometryHandle::Make(
            GetResourceDomainRegistry().Allocate(ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)),
            GeometryHandle::SlotRef{3, 1});

        Check(!f.ring.Retire(stale, MakeToken(1)), "T5 前置：陈旧句柄被拒");

        Payload *payload = Fresh();
        const GeometryHandle live = f.ring.Acquire(payload);
        Check(!f.ring.Retire(live, GpuSubmissionToken()), "T5 前置：缺凭据被拒");

        const auto s = f.ring.GetStats();
        Check(s.rejected_stale == 1, "T5 rejected_stale 必须为 1");
        Check(s.rejected_token == 1, "T5 rejected_token 必须为 1");
        Check(s.retire_rejected == 2, "T5 总拒绝数必须为 2");

        f.slots.Release(live);
        Check(f.ring.DiscardAll() == 1, "T5 载荷必须由授权表恰好销毁一次");
    }

    // ── T8：借用 + 退役组合：两种完成顺序都不得提前销毁 ────────────────
    void TestRetireWithActiveBorrowBothOrders()
    {
        // 顺序 A：GPU 先完成，CPU 借用后归还。
        {
            Fixture f;

            Payload *payload = Fresh();
            const GeometryHandle handle = f.ring.Acquire(payload);

            ResourceBorrow<GeometryAssetTag, Payload> borrow(f.slots, handle);
            Check(borrow.IsValid(), "T8 前置：借用必须成功");

            Check(f.ring.Retire(handle, MakeToken(20)), "T8 借用期间退役必须受理");
            Check(!f.slots.IsAlive(handle), "T8 受理后句柄必须立即失效");
            Check(f.ring.WaitingBorrowCount() == 1, "T8 必须记一条等待借用");
            Check(f.ring.GetStats().retired_deferred == 1, "T8 必须计入推迟退役");

            const int destroyed_before = Payload::destroyed;

            TestOracle complete;
            complete.result = SubmissionCompletion::Complete;

            Check(f.ring.Pump(&complete) == 0,
                  "T8 借用未归还时 GPU 完成不得销毁");
            Check(Payload::destroyed == destroyed_before,
                  "T8 借用未归还时载荷必须存活");
            Check(borrow.Get() == payload, "T8 借用期内载荷必须仍然有效");

            borrow.Reset();
            Check(f.ring.Pump(&complete) == 1,
                  "T8 归还且完成后必须销毁恰好一次");
            Check(Payload::destroyed == destroyed_before + 1,
                  "T8 载荷必须恰好销毁一次");
            Check(f.ring.GetStats().committed_deferred == 1,
                  "T8 推迟载荷必须补交入队");
        }

        // 顺序 B：CPU 借用先归还，GPU 后完成。
        {
            Fixture f;

            Payload *payload = Fresh();
            const GeometryHandle handle = f.ring.Acquire(payload);

            ResourceBorrow<GeometryAssetTag, Payload> borrow(f.slots, handle);
            Check(f.ring.Retire(handle, MakeToken(21)), "T8b 退役必须受理");

            const int destroyed_before = Payload::destroyed;

            borrow.Reset();

            TestOracle pending;
            pending.result = SubmissionCompletion::Pending;
            Check(f.ring.Pump(&pending) == 0, "T8b 完成前不得销毁");
            Check(Payload::destroyed == destroyed_before, "T8b 载荷必须存活");

            TestOracle complete;
            complete.result = SubmissionCompletion::Complete;
            Check(f.ring.Pump(&complete) == 1, "T8b 完成后必须销毁一次");
        }
    }

    // ── T9：真实队列预留失败 —— 句柄与载荷都不得改变 ────────────────────
    void TestQueueReserveFailureKeepsEverything()
    {
        Fixture f;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);

        f.queue.SetReserveFailureForTesting(true);

        Check(!f.ring.Retire(handle, MakeToken(30)),
              "T9 预留失败必须返回 false");
        Check(f.ring.GetStats().rejected_queue == 1, "T9 必须归因为队列容量");
        Check(f.slots.IsAlive(handle), "T9 失败后句柄必须仍然有效");
        Check(f.ring.Resolve(handle) == payload, "T9 失败后载荷所有权不得改变");
        Check(f.ring.PendingRetirementCount() == 0, "T9 失败不得入队");
        Check(f.queue.ReservedCount() == 0, "T9 失败必须取消预留");

        f.queue.SetReserveFailureForTesting(false);

        // 恢复后必须可重试，且恰好入队一条。
        Check(f.ring.Retire(handle, MakeToken(31)), "T9 恢复后必须可重试成功");
        Check(f.ring.PendingRetirementCount() == 1, "T9 重试必须入队一条");

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;
        Check(f.ring.Pump(&complete) == 1, "T9 收尾必须销毁一次");
    }

    // ── T10：详细结论可区分「待借用」与「什么都没发生」──────────────────
    void TestDetailedResults()
    {
        Fixture f;

        const int alive_before = Payload::alive;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);

        // 无效凭据：拒绝且句柄仍有效。
        Check(f.ring.RetireDetailed(handle, GpuSubmissionToken(), "no-token")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedNoToken,
              "T10 无凭据必须归因为 RejectedNoToken");
        Check(f.ring.Resolve(handle) == payload, "T10 拒绝后句柄必须仍然有效");

        // 有借用时：受理但等待归还。
        ResourceBorrow<GeometryAssetTag, Payload> borrow(f.slots, handle);
        Check(borrow.IsValid(), "T10 前置：借用必须成功");

        Check(f.ring.RetireDetailed(handle, MakeToken(41), "borrowed")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RetiredPendingUses,
              "T10 有借用时必须返回 RetiredPendingUses");
        Check(f.ring.Resolve(handle) == nullptr, "T10 受理后句柄必须当场失效");

        // 重复退役：归因为句柄已失效。
        Check(f.ring.RetireDetailed(handle, MakeToken(42), "again")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedStale,
              "T10 重复退役必须归因为 RejectedStale");

        borrow.Reset();

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;
        Check(f.ring.Pump(&complete) == 1, "T10 归还后必须恰好销毁一次");
        Check(Payload::alive == alive_before, "T10 收尾不得残留本次载荷");
    }

    // ── T11：CPU-only 环无票据退役，GPU 环不得冒充 ──────────────────────
    void TestCpuOnlyRetirementWithoutToken()
    {
        {
            GeoMap slots;
            slots.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

            DeferredRetirementQueue queue;
            ResourceRetirementRing<GeometryAssetTag, Payload> ring(slots, queue, true);

            const int destroyed_before = Payload::destroyed;

            Payload *payload = Fresh();
            const GeometryHandle handle = ring.Acquire(payload);

            Check(ring.RetireCpuOnly(handle, "cpu-only")
                      == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::Retired,
                  "T11 CPU-only 环无票据退役必须被受理");
            Check(ring.Resolve(handle) == nullptr, "T11 受理后句柄必须当场失效");
            Check(Payload::destroyed == destroyed_before + 1,
                  "T11 CPU-only 载荷必须当场销毁一次");
            Check(queue.GetRecords().GetCount() == 0,
                  "T11 CPU-only 不得占用 GPU 队列");
        }

        // GPU 环不得用 CPU 结论冒充完成。
        {
            GeoMap slots;
            slots.BindDomain(GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Geometry)));

            DeferredRetirementQueue queue;
            ResourceRetirementRing<GeometryAssetTag, Payload> ring(slots, queue, false);

            Payload *payload = Fresh();
            const GeometryHandle handle = ring.Acquire(payload);

            Check(ring.RetireCpuOnly(handle, "cheat")
                      == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedNoToken,
                  "T11 非 CPU-only 环不得免票据退役");
            Check(ring.Resolve(handle) == payload, "T11 拒绝后句柄必须仍然有效");

            // 收尾：用真实凭据退役。
            Check(ring.Retire(handle, MakeToken(51)), "T11 收尾必须可用真实凭据退役");

            TestOracle complete;
            complete.result = SubmissionCompletion::Complete;
            ring.Pump(&complete);
        }
    }

    // ── T12/T13：无法判定完成时一律 fail-closed ──────────────────────────
    void TestUndecidableCompletionKeepsPayload()
    {
        // T12：Unknown（设备丢失 / 记录冲刷都归到这里）不得销毁。
        {
            Fixture f;

            Payload *payload = Fresh();
            const GeometryHandle handle = f.ring.Acquire(payload);
            Check(f.ring.Retire(handle, MakeToken(60), "unknown"), "T12 前置：退役必须受理");

            const int destroyed_before = Payload::destroyed;

            TestOracle unknown;
            unknown.result = SubmissionCompletion::Unknown;

            Check(f.ring.Pump(&unknown) == 0, "T12 Unknown 不得销毁");
            Check(Payload::destroyed == destroyed_before, "T12 Unknown 载荷必须存活");
            Check(f.ring.PendingRetirementCount() == 1, "T12 Unknown 必须保留记录");
            Check(f.queue.GetStats().unknown_kept == 1, "T12 必须归因为无法判定");

            // 再泵一次仍然保留（Unknown 不是「过一次就放行」）。
            Check(f.ring.Pump(&unknown) == 0, "T12 重复 Unknown 仍不得销毁");
            Check(f.queue.GetStats().unknown_kept == 2, "T12 每次 Unknown 都要计数");

            // 设备恢复后：仍恰好一次。
            TestOracle complete;
            complete.result = SubmissionCompletion::Complete;
            Check(f.ring.Pump(&complete) == 1, "T12 恢复后必须销毁恰好一次");
            Check(f.ring.PendingRetirementCount() == 0, "T12 恢复后队列必须清空");
            Check(f.ring.Pump(&complete) == 0, "T12 不得重复销毁");
        }

        // T13：没有判定器 ⇒ 没有任何判定依据 ⇒ 全部保留。
        {
            Fixture f;

            Payload *payload = Fresh();
            const GeometryHandle handle = f.ring.Acquire(payload);
            Check(f.ring.Retire(handle, MakeToken(61), "no-oracle"), "T13 前置：退役必须受理");

            const int destroyed_before = Payload::destroyed;

            Check(f.ring.Pump(nullptr) == 0, "T13 无判定器不得销毁");
            Check(Payload::destroyed == destroyed_before, "T13 无判定器载荷必须存活");
            Check(f.ring.PendingRetirementCount() == 1, "T13 无判定器必须保留记录");

            TestOracle complete;
            complete.result = SubmissionCompletion::Complete;
            Check(f.ring.Pump(&complete) == 1, "T13 补齐判定器后必须销毁恰好一次");
        }
    }

    // ── T14：提交不分配 —— 预留成功后关掉分配闸门仍必须提交成功 ──────────
    void TestCommitDoesNotAllocate()
    {
        Fixture f;

        DeferredRetirementQueue::RetirementReservation reservation;
        Check(f.queue.Reserve(reservation, 1, 1), "T14 前置：预留必须成功");

        // 预留已占住容量：此后任何「新分配都会失败」的闸门都不该影响提交。
        f.queue.SetReserveFailureForTesting(true);

        // 载荷对队列是不透明指针，这里只验证协议，不解引用。
        void *opaque = reinterpret_cast<void *>(static_cast<uintptr_t>(1));

        Check(f.queue.CommitReservation(reservation, 1, 1, opaque, &f.queue, NoopRelease,
                                        MakeToken(70), "no-alloc"),
              "T14 分配闸门关闭后提交仍必须成功");
        Check(f.queue.GetRecords().GetCount() == 1, "T14 提交必须入队一条");
        Check(f.queue.ReservedCount() == 0, "T14 提交必须消费预留");
        Check(f.queue.GetStats().rejected_capacity == 0, "T14 提交不得走分配失败路径");

        f.queue.SetReserveFailureForTesting(false);

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;
        Check(f.queue.Pump(&complete, &f.queue) == 1, "T14 收尾必须释放恰好一条");
    }

    // ── T15：免票据资格必须来自真实使用闭包，而不是调用方布尔值 ──────────
    void TestCpuOnlyNeedsRealDomainProof()
    {
        // 声明 cpu_only=true，但槽表绑定的是 DeviceBound 域：GPU 仍可能在使用，
        // 调用方的布尔值不构成「无 GPU 使用」的证明。
        GeoMap slots;
        slots.BindDomain(GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::Device(ResourceKind::Geometry, 1, 1)));
        Check(slots.BindDeviceGeneration(1), "T15 前置：设备代际必须可绑定");

        DeferredRetirementQueue queue;
        ResourceRetirementRing<GeometryAssetTag, Payload> ring(slots, queue, true);

        const int destroyed_before = Payload::destroyed;

        Payload *payload = Fresh();
        const GeometryHandle handle = ring.Acquire(payload);
        Check(handle.IsValid(), "T15 前置：登记必须成功");

        Check(ring.RetireCpuOnly(handle, "lie")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedNoToken,
              "T15 调用方布尔值不是 GPU 无使用证明");
        Check(ring.Resolve(handle) == payload, "T15 拒绝后句柄必须仍然有效");
        Check(Payload::destroyed == destroyed_before, "T15 拒绝不得提前销毁");
        Check(ring.GetStats().rejected_token == 1, "T15 拒绝必须可归因");
        Check(queue.GetRecords().GetCount() == 0, "T15 拒绝不得入队");

        // 收尾：用真实凭据退役，证明拒绝没有把资源变成不可回收。
        Check(ring.Retire(handle, MakeToken(80)), "T15 收尾必须可用真实凭据退役");

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;
        Check(ring.Pump(&complete) == 1, "T15 收尾必须销毁恰好一次");
    }

    // ── T16：提交违约不得谎报「什么都没发生」─────────────────────────────
    void TestCommitViolationDefersInsteadOfLying()
    {
        Fixture f;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);

        const int destroyed_before = Payload::destroyed;

        f.queue.SetCommitFailureForTesting(true);

        Check(f.ring.RetireDetailed(handle, MakeToken(90), "commit-violation")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RetiredPendingUses,
              "T16 提交违约必须报告已受理（句柄已失效）");
        Check(!f.slots.IsAlive(handle), "T16 句柄已失效必须与 true 结论一致");
        Check(f.ring.WaitingBorrowCount() == 1, "T16 载荷必须留在等待表");
        Check(f.queue.ReservedCount() == 0, "T16 必须归还预留容量");
        Check(f.queue.GetRecords().GetCount() == 0, "T16 违约不得入队");
        Check(f.ring.GetStats().commit_deferred == 1, "T16 必须可归因");
        Check(Payload::destroyed == destroyed_before, "T16 违约不得销毁");

        // 违约期间反复 Pump：载荷与等待项都必须留下，绝不丢载荷。
        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;

        Check(f.ring.Pump(&complete) == 0, "T16 违约未恢复时不得销毁");
        Check(f.ring.WaitingBorrowCount() == 1, "T16 违约未恢复时等待项必须保留");
        Check(Payload::destroyed == destroyed_before, "T16 违约未恢复时载荷必须存活");

        f.queue.SetCommitFailureForTesting(false);

        Check(f.ring.Pump(&complete) == 1, "T16 恢复后必须补交并恰好销毁一次");
        Check(f.ring.WaitingBorrowCount() == 0, "T16 补交后等待表必须清空");
        Check(f.ring.GetStats().committed_deferred == 1, "T16 必须计入补交");
        Check(Payload::destroyed == destroyed_before + 1, "T16 载荷必须恰好销毁一次");
        Check(f.ring.Pump(&complete) == 0, "T16 不得重复销毁");
    }

    // ── T17：依赖阻塞重试 —— 准入闸门与退役事务的组合 ────────────────────
    //
    // 环自己从不返回 RejectedDependents（「由上层准入保证」），所以「有依赖者就
    // 不得退役」这条纪律完全落在调用方身上。这里把准入、环、队列、泵动接成一条
    // 完整流程，钉住阻塞期间零副作用、重试必须重新准备、放行后恰好销毁一次。
    void TestAdmissionBlockedRetryRetiresOnce()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        Payload *asset_payload = Fresh();
        const GeometryHandle asset = f.ring.Acquire(asset_payload);
        const ResourceRef asset_ref = ResourceRef::Of(asset);

        // 依赖方与被依赖方同表同域：图只关心身份，不关心 kind 是否不同。
        Payload *user_payload = Fresh();
        const GeometryHandle user = f.ring.Acquire(user_payload);
        const ResourceRef user_ref = ResourceRef::Of(user);

        Check(graph.Add(user_ref, asset_ref, "assemble"), "T17 前置：登记依赖必须成功");

        UnloadAdmission result;
        const ResourceDependencyGraph::DependencySet blocked =
            admission.PrepareSet(asset_ref, result);

        Check(result == UnloadAdmission::BlockedByDependents, "T17 有依赖者时准入必须阻塞");
        Check(blocked.count == 1, "T17 依赖者计数必须为 1");
        Check(admission.CommitSet(asset_ref, blocked) == UnloadAdmission::BlockedByDependents,
              "T17 复核后仍必须阻塞");

        // 阻塞期间退役事务必须一字未动。
        Check(f.slots.IsAlive(asset), "T17 阻塞后句柄必须仍然有效");
        Check(f.ring.Resolve(asset) == asset_payload, "T17 阻塞后所有权不得改变");
        Check(f.ring.GetStats().retired == 0, "T17 阻塞期间不得受理退役");
        Check(f.ring.PendingRetirementCount() == 0, "T17 阻塞期间不得入队");
        Check(f.queue.ReservedCount() == 0, "T17 阻塞期间不得留下预留");
        Check(graph.GetStats().edge_count == 1, "T17 阻塞不得改变依赖集合");

        // 解除最后一条依赖后：旧快照条数已变，复用必须被身份级复核拒绝。
        Check(graph.Remove(user_ref, asset_ref, "assemble"), "T17 前置：解除依赖必须成功");
        Check(admission.CanRetryAfterRelease(asset_ref), "T17 解除后必须报告可重试");
        Check(admission.CommitSet(asset_ref, blocked) == UnloadAdmission::Revalidated,
              "T17 重试不得复用阻塞期的旧快照");

        UnloadAdmission retry_result;
        const ResourceDependencyGraph::DependencySet fresh =
            admission.PrepareSet(asset_ref, retry_result);

        Check(retry_result == UnloadAdmission::Allowed, "T17 重新准备后必须允许");
        Check(admission.CommitSet(asset_ref, fresh) == UnloadAdmission::Allowed,
              "T17 重新准备后复核必须允许");

        const int destroyed_before = Payload::destroyed;

        Check(f.ring.RetireDetailed(asset, MakeToken(100), "admitted")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::Retired,
              "T17 准入放行后退役必须受理");
        Check(!f.slots.IsAlive(asset), "T17 受理后句柄必须立即失效");

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;

        Check(f.ring.Pump(&complete) == 1, "T17 完成后必须销毁恰好一次");
        Check(Payload::destroyed == destroyed_before + 1, "T17 载荷必须恰好销毁一次");
        Check(f.ring.Pump(&complete) == 0, "T17 不得重复销毁");

        Check(f.ring.Retire(user, MakeToken(101)), "T17 依赖方退役必须受理");
        Check(f.ring.Pump(&complete) == 1, "T17 依赖方必须恰好销毁一次");
    }

    // ── T18：预留失败/取消 × 依赖阻塞 ────────────────────────────────────
    void TestReserveFailureKeepsDependencyAndRetries()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        Payload *asset_payload = Fresh();
        const GeometryHandle asset = f.ring.Acquire(asset_payload);
        const ResourceRef asset_ref = ResourceRef::Of(asset);

        Payload *user_payload = Fresh();
        const GeometryHandle user = f.ring.Acquire(user_payload);
        const ResourceRef user_ref = ResourceRef::Of(user);

        Check(graph.Add(user_ref, asset_ref, "assemble"), "T18 前置：登记依赖必须成功");

        const int destroyed_before = Payload::destroyed;

        // ① 队列预留失败：句柄、载荷、依赖边三者都必须原样保留。
        f.queue.SetReserveFailureForTesting(true);

        Check(f.ring.RetireDetailed(asset, MakeToken(110), "reserve-fail")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedQueue,
              "T18 预留失败必须报 RejectedQueue");
        Check(f.slots.IsAlive(asset), "T18 预留失败后句柄必须仍然有效");
        Check(f.ring.Resolve(asset) == asset_payload, "T18 载荷必须仍归原 owner");
        Check(graph.GetStats().edge_count == 1, "T18 预留失败不得摘掉依赖边");
        Check(f.queue.ReservedCount() == 0, "T18 失败不得留下预留");
        Check(f.ring.PendingRetirementCount() == 0, "T18 失败不得入队");
        Check(Payload::destroyed == destroyed_before, "T18 失败不得销毁");
        Check(f.ring.GetStats().rejected_queue == 1, "T18 拒绝必须可归因");

        f.queue.SetReserveFailureForTesting(false);

        // ② 队列已恢复但依赖仍在：准入仍必须阻塞，不得借恢复之名放行。
        UnloadAdmission result;
        const ResourceDependencyGraph::DependencySet blocked =
            admission.PrepareSet(asset_ref, result);

        Check(result == UnloadAdmission::BlockedByDependents,
              "T18 依赖未解除时准入必须仍阻塞");
        Check(admission.CommitSet(asset_ref, blocked) == UnloadAdmission::BlockedByDependents,
              "T18 复核后仍必须阻塞");
        Check(f.slots.IsAlive(asset), "T18 阻塞后句柄必须仍然有效");

        // ③ 解除依赖后重试：必须成功且恰好销毁一次。
        Check(graph.Remove(user_ref, asset_ref, "assemble"), "T18 前置：解除依赖必须成功");

        UnloadAdmission retry_result;
        const ResourceDependencyGraph::DependencySet fresh =
            admission.PrepareSet(asset_ref, retry_result);

        Check(retry_result == UnloadAdmission::Allowed, "T18 解除后必须允许");
        Check(admission.CommitSet(asset_ref, fresh) == UnloadAdmission::Allowed,
              "T18 复核必须允许");
        Check(f.ring.Retire(asset, MakeToken(111)), "T18 重试退役必须受理");

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;

        Check(f.ring.Pump(&complete) == 1, "T18 重试后必须恰好销毁一次");
        Check(Payload::destroyed == destroyed_before + 1, "T18 载荷必须恰好销毁一次");

        // ④ 取消路径：借用未归还 ⇒ 预留必须取消、容量归还，载荷留在等待表。
        Payload *deferred_payload = Fresh();
        const GeometryHandle deferred = f.ring.Acquire(deferred_payload);

        ResourceBorrow<GeometryAssetTag, Payload> borrow(f.slots, deferred);
        Check(borrow.IsValid(), "T18 前置：借用必须成功");

        Check(f.ring.RetireDetailed(deferred, MakeToken(112), "cancel-path")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RetiredPendingUses,
              "T18 借用未归还必须受理并推迟");
        Check(f.queue.ReservedCount() == 0, "T18 推迟必须取消预留、归还容量");
        Check(f.ring.PendingRetirementCount() == 0, "T18 推迟时不得入队");
        Check(f.ring.WaitingBorrowCount() == 1, "T18 载荷必须留在等待表");
        Check(Payload::destroyed == destroyed_before + 1, "T18 推迟时不得销毁");

        borrow.Reset();

        Check(f.ring.Pump(&complete) == 1, "T18 归还后必须补交并恰好销毁一次");
        Check(f.ring.GetStats().committed_deferred == 1, "T18 必须计入补交");
        Check(f.ring.WaitingBorrowCount() == 0, "T18 等待表必须清空");
        Check(Payload::destroyed == destroyed_before + 2, "T18 推迟载荷必须恰好销毁一次");

        Check(f.ring.Retire(user, MakeToken(113)), "T18 依赖方退役必须受理");
        Check(f.ring.Pump(&complete) == 1, "T18 依赖方必须恰好销毁一次");
    }

    // ── T19：重复退休/归还 × 准入放行 ────────────────────────────────────
    void TestDuplicateRetireAndReturnDuringDefer()
    {
        Fixture f;
        ResourceDependencyGraph graph;
        ResourceUnloadAdmission admission(graph);

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);
        const ResourceRef ref = ResourceRef::Of(handle);

        UnloadAdmission result;
        const ResourceDependencyGraph::DependencySet prepared =
            admission.PrepareSet(ref, result);

        Check(result == UnloadAdmission::Allowed, "T19 前置：无依赖必须允许");
        Check(admission.CommitSet(ref, prepared) == UnloadAdmission::Allowed,
              "T19 前置：复核必须允许");

        ResourceBorrow<GeometryAssetTag, Payload> borrow(f.slots, handle);
        Check(borrow.IsValid(), "T19 前置：借用必须成功");

        const int destroyed_before = Payload::destroyed;

        Check(f.ring.RetireDetailed(handle, MakeToken(120), "first")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RetiredPendingUses,
              "T19 首次退役必须受理并推迟");
        Check(f.ring.WaitingBorrowCount() == 1, "T19 必须记一条等待");

        // ① 推迟窗口内重复退役：句柄已失效 ⇒ RejectedStale，不得重复入队/等待。
        Check(f.ring.RetireDetailed(handle, MakeToken(121), "dup")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedStale,
              "T19 重复退役必须被拒");
        Check(f.ring.GetStats().rejected_stale == 1, "T19 重复退役必须可归因");
        Check(f.ring.WaitingBorrowCount() == 1, "T19 重复退役不得新增等待项");
        Check(f.ring.PendingRetirementCount() == 0, "T19 重复退役不得入队");
        Check(f.queue.ReservedCount() == 0, "T19 重复退役不得留下预留");

        // ② 重复归还：第二次必须报告未归还，且不得提前清掉等待项或重复交付。
        borrow.Reset();
        Check(!borrow.IsValid(), "T19 归还后借用必须失效");

        borrow.Reset();
        Check(!f.slots.ReturnBorrow(handle), "T19 重复归还必须被拒");
        Check(f.ring.WaitingBorrowCount() == 1, "T19 重复归还不得提前清掉等待项");

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;

        Check(f.ring.Pump(&complete) == 1, "T19 必须恰好交付一次");
        Check(Payload::destroyed == destroyed_before + 1, "T19 载荷必须恰好销毁一次");
        Check(f.ring.GetStats().committed_deferred == 1, "T19 补交必须恰好一次");
        Check(f.ring.Pump(&complete) == 0, "T19 不得重复销毁");

        // ③ 销毁之后再退役同一句柄：仍必须被拒，身份绝不复活。
        Check(f.ring.RetireDetailed(handle, MakeToken(122), "after-destroy")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedStale,
              "T19 销毁后重复退役必须被拒");
        Check(Payload::destroyed == destroyed_before + 1, "T19 销毁计数不得再变");
    }

    // ── T20：owner 关闭 × 推迟退役 ───────────────────────────────────────
    void TestOwnerCloseWaitsForDeferredRetirement()
    {
        Fixture f;
        ResourceDependencyGraph graph;

        Payload *payload = Fresh();
        const GeometryHandle handle = f.ring.Acquire(payload);

        ResourceBorrow<GeometryAssetTag, Payload> borrow(f.slots, handle);
        Check(borrow.IsValid(), "T20 前置：借用必须成功");
        Check(f.ring.RetireDetailed(handle, MakeToken(130), "deferred")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RetiredPendingUses,
              "T20 退役必须受理并推迟");

        const int destroyed_before = Payload::destroyed;

        // ① 等待表在场 ⇒ owner 关闭必须被阻塞，且占用可归因。
        GeoMap::CloseBlockers blockers;

        Check(f.slots.TryClose(&graph, &blockers) == GeoMap::CloseResult::BlockedByUses,
              "T20 借用未归还时关闭必须被阻塞");
        Check(blockers.borrow_slots == 1, "T20 必须报出借用占用");
        Check(blockers.dependency_leases == 0, "T20 无租约时不得误报租约占用");
        Check(!f.slots.ClosedViaAdmission(), "T20 阻塞时不得记为经准入关闭");
        Check(Payload::destroyed == destroyed_before, "T20 关闭被阻塞不得销毁载荷");

        // ② 关闭尝试已让旧句柄失效：此后不得新生产。
        Check(!f.slots.IsAlive(handle), "T20 关闭尝试后旧句柄必须失效");

        const GeometryHandle rejected = f.ring.Acquire(Fresh());
        Check(!rejected.IsValid(), "T20 关闭后不得新生产");
        Check(Payload::destroyed == destroyed_before + 1,
              "T20 被拒的新载荷必须回滚销毁，不得泄漏");

        // ③ 归还 + 泵动清干净后，关闭必须经准入成功。
        borrow.Reset();

        TestOracle complete;
        complete.result = SubmissionCompletion::Complete;

        Check(f.ring.Pump(&complete) == 1, "T20 归还且完成后必须恰好销毁一次");
        Check(Payload::destroyed == destroyed_before + 2, "T20 载荷必须恰好销毁一次");
        Check(f.ring.WaitingBorrowCount() == 0, "T20 等待表必须清空");

        Check(f.slots.TryClose(&graph, &blockers) == GeoMap::CloseResult::Closed,
              "T20 占用清完后关闭必须成功");
        Check(f.slots.ClosedViaAdmission(), "T20 必须记为经准入关闭");
        Check(!blockers.Any(), "T20 成功关闭时不得残留占用");

        // ④ 关闭后：泵动不得复活，重复退役/归还必须被拒，重复关闭可判定。
        Check(f.ring.Pump(&complete) == 0, "T20 关闭后泵动不得再销毁");
        Check(Payload::destroyed == destroyed_before + 2, "T20 关闭后销毁计数不得再变");
        Check(f.ring.RetireDetailed(handle, MakeToken(131), "after-close")
                  == ResourceRetirementRing<GeometryAssetTag, Payload>::RetireResult::RejectedStale,
              "T20 关闭后重复退役必须被拒");
        Check(!f.slots.ReturnBorrow(handle), "T20 关闭后重复归还必须被拒");
        Check(f.slots.TryClose(&graph, &blockers) == GeoMap::CloseResult::AlreadyClosed,
              "T20 重复关闭必须可判定");
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestRetirementTransaction"));

    TestStaleHandleRejected();
    TestInvalidTokenKeepsHandleAlive();
    TestQueueRejectionKeepsHandle();
    TestSuccessfulRetire();
    TestDuplicateRetireRejected();
    TestRejectionAttribution();
    TestRetireWithActiveBorrowBothOrders();
    TestQueueReserveFailureKeepsEverything();
    TestDetailedResults();
    TestCpuOnlyRetirementWithoutToken();
    TestUndecidableCompletionKeepsPayload();
    TestCommitDoesNotAllocate();
    TestCpuOnlyNeedsRealDomainProof();
    TestCommitViolationDefersInsteadOfLying();
    TestAdmissionBlockedRetryRetiresOnce();
    TestReserveFailureKeepsDependencyAndRetries();
    TestDuplicateRetireAndReturnDuringDefer();
    TestOwnerCloseWaitsForDeferredRetirement();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestRetirementTransaction: %d 项通过，%d 项失败 ===", g_passed, g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestRetirementTransaction: %d 项全部通过 ===", g_passed);
    return 0;
}
