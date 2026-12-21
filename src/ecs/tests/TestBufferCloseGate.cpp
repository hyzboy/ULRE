// TestBufferCloseGate.cpp —— 上下文关闭闸门（C03 关闭侧）行为用例
//
// 目标：关闭不得在还有「录制中 / 已录制未提交」命令单元时进入静默点。
// 设备层明确不代命令所有者确认丢弃，`vkDeviceWaitIdle` 也不能证明这些内容
// 以后不会再提交。因此：
//   · 存在录制/已录制单元 ⇒ Close 必须 Blocked，且不得标记为已关闭；
//   · Blocked 可重试（幂等），不是因为「第一次已经关了一半」而改变结论；
//   · 所有者确认丢弃后 ⇒ Close 成功，且恰好关闭一次。
//
// 纯 CPU：使用空上下文（无 GPU 设备）与生产 ResourceUseSet，不创建 Vulkan 设备。

#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/core/CredentialRetireBook.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/VKDeviceClose.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using namespace hgl::scene;

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestBufferCloseGate 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    /// G1-d 用的最小载荷：只记录销毁次数，不持有任何 GPU 对象。
    struct CloseGateFakeBuffer : BufferOwner
    {
        int *destroy_counter = nullptr;

        CloseGateFakeBuffer(int *counter)
            : destroy_counter(counter)
        {
            buffer_kind = BufferKind::Index;
        }

        ~CloseGateFakeBuffer() override
        {
            if (destroy_counter)
                ++*destroy_counter;
        }
    };
    /**
     * 载荷所有权的**唯一**分配点。
     *
     * 生产侧 BufferManager 用 `delete` 销毁载荷（BufferOwner 所有权契约），
     * 夹具必须同口径创建后移交。把分配收在这一个函数里，避免裸 `new` 扩散到
     * 每个用例；除此之外测试代码不再直接分配或销毁载荷。
     */
    static CloseGateFakeBuffer * NewPayload(int *counter)
    {
        return new CloseGateFakeBuffer(counter);
    }

    /// 一条仍在录制的命令单元（用途集合进入 Recording）。
    bool BeginRecordingUnit(ResourceUseSet &set, CommandOwner &owner, const uint64 owner_id)
    {
        owner.id         = owner_id;
        owner.generation = 1;

        if (!set.Open(owner, 8u, true, "close-gate"))
            return false;

        return set.BeginRecording().Ok();
    }

    // ── G1-a：仍有录制中的命令单元 ⇒ 必须 Blocked ──────────────────────────
    void TestRecordingUnitBlocksClose()
    {
        GraphicsContext graphics(nullptr);

        ResourceUseSet set;
        CommandOwner owner{};

        if (!Check(BeginRecordingUnit(set, owner, 9001u), "G1-a 命令单元必须进入录制"))
            return;

        const DeviceCloseReport blocked = graphics.Close();

        Check(blocked.status == DeviceCloseStatus::Blocked,
              "G1-a 仍有录制中单元时关闭必须 Blocked");
        Check(!graphics.IsClosed(),
              "G1-a Blocked 不得把上下文标记为已关闭");

        // 重试：结论必须一致，不能因为「第一次已走过某些阶段」而放行。
        Check(graphics.Close().status == DeviceCloseStatus::Blocked,
              "G1-a 阻塞未解除前重试必须仍然 Blocked");
        Check(!graphics.IsClosed(), "G1-a 重试失败后仍不得标记为已关闭");
    }

    // ── G1-b：已录制未提交 ⇒ 必须 Blocked ──────────────────────────────────
    void TestRecordedUnitBlocksClose()
    {
        GraphicsContext graphics(nullptr);

        ResourceUseSet set;
        CommandOwner owner{};

        if (!Check(BeginRecordingUnit(set, owner, 9002u), "G1-b 命令单元必须进入录制"))
            return;

        Check(set.EndRecording().Ok(), "G1-b 必须完成录制");

        const DeviceCloseReport blocked = graphics.Close();

        Check(blocked.status == DeviceCloseStatus::Blocked,
              "G1-b 已录制未提交时关闭必须 Blocked");
        Check(!graphics.IsClosed(), "G1-b Blocked 不得标记为已关闭");
    }

    // ── G1-d：凭据簿仍有未交接请求 ⇒ 必须 Blocked，不得整体清空 ─────────────
    void TestPendingCredentialBookBlocksClose()
    {
        GraphicsContext graphics(nullptr);

        CredentialRetireBook *const book = graphics.GetCredentialRetireBook();

        if (!Check(book != nullptr, "G1-d 必须能访问凭据退休簿"))
            return;

        // 造一个真实有效的 IBO 身份（与上下文无关的独立域），只验交接责任，
        // 不涉及 GPU。
        BufferSlotMap      slots;
        DeferredRetirementQueue queue;
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

        if (!Check(domain != 0 && slots.BindDomain(domain), "G1-d 独立域必须可绑定"))
            return;

        int destroyed = 0;
        CloseGateFakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = CommitBufferRegistration(slots, payload);

        if (!Check(handle.IsValid(), "G1-d 身份必须登记成功"))
            return;

        Check(book->ParkIBO(handle), "G1-d park 必须成功");
        Check(book->PendingCount() == 1, "G1-d 前置：簿里必须有一条待派发请求");

        const DeviceCloseReport blocked = graphics.Close();

        Check(blocked.status == DeviceCloseStatus::Blocked,
              "G1-d 凭据簿未清空时关闭必须 Blocked");
        Check(book->PendingCount() == 1,
              "G1-d 不得用 Clear 冒充逐条交接");
        Check(!graphics.IsClosed(), "G1-d 不得把上下文标记为已关闭");

        // 逐条摘除（模拟交接完成）之后才允许收尾。
        book->RemoveIBOAt(0);
        Check(book->PendingCount() == 0, "G1-d 交接后簿必须清空");

        const DeviceCloseReport closed = graphics.Close();
        Check(closed.IsTerminalSuccess(), "G1-d 交接完成后关闭必须成功");
        Check(graphics.IsClosed(), "G1-d 成功后必须标记为已关闭");
    }

    /**
     * 关闭状态机的可控替身（纯 CPU）。
     *
     * `drain_fail` 模拟「用途索引仍有访问租约」：这一阶段失败必须是**可重试
     * Blocked**，且在其之前不得销毁任何依赖或设备。
     */
    struct FakeCloseHooks final : IDeviceCloseHooks
    {
        bool drain_fail = false;
        bool retire_fail = false;
        bool seal_fail = false;
        bool quiesce_stale = false;
        bool drain_done = false;
        bool gate_done_state = false;
        bool seal_done = false;
        bool dependents_destroyed = false;
        bool device_destroyed = false;
        int  drain_calls = 0;
        int  seal_calls = 0;
        int  dependents_calls = 0;
        int  retire_calls = 0;
        int  quiesce_calls = 0;

        bool StopAdmissions     (DeviceCloseReport &) override { return true; }
        bool StopProducers      (DeviceCloseReport &) override { return true; }
        bool ResolveRecorded    (DeviceCloseReport &) override { return true; }
        bool DrainSubmitted     (const DeviceClosePolicy &,DeviceCloseReport &) override { return true; }
        bool Quiesce            (DeviceCloseReport &) override { ++quiesce_calls; return true; }
        bool GateAlreadyDrained () const override { return gate_done_state; }
        bool QuiesceStillProven  () const override { return !quiesce_stale; }
        bool RetireResources    (DeviceCloseReport &io) override
        {
            ++retire_calls;

            if(!retire_fail)
                return true;

            io.reason = "fake retire failure";
            return false;
        }
        bool CloseDomains       (DeviceCloseReport &) override { return true; }

        bool SealUseIndex       (const DeviceClosePolicy &,DeviceCloseReport &io) override
        {
            ++seal_calls;

            if(seal_fail)
            {
                io.use_index_leases = 2u;
                io.reason = "retirement access not drained: leases=2 in_flight=0";
                return false;
            }

            seal_done = true;
            return true;
        }

        bool DrainUseIndex      (const DeviceClosePolicy &,DeviceCloseReport &io) override
        {
            ++drain_calls;

            if(drain_fail)
            {
                io.use_index_leases = 1u;
                io.reason = "use-index not drained: leases=1 in_flight=0";
                return false;
            }

            drain_done = true;
            return true;
        }

        bool DestroyDependents  (DeviceCloseReport &) override
        {
            // 依赖销毁必须晚于索引排空与退休期封门：未排空就拆依赖正是本用例
            // 要钉住的缺陷。
            ++dependents_calls;
            dependents_destroyed = true;
            return true;
        }

        bool DestroyDevice      (DeviceCloseReport &) override
        {
            device_destroyed = true;
            return true;
        }

        bool IsDeviceLost       () const override { return false; }
        void SampleResidual     (DeviceCloseReport &) const override {}
    };

    // ── G1-e：索引未排空 ⇒ 可重试 Blocked，且不销毁任何依赖/设备 ──────────
    void TestUseIndexDrainBlocksBeforeDependents()
    {
        FakeCloseHooks hooks;
        DeviceClosePolicy policy;
        DeviceCloseReport report;

        hooks.drain_fail = true;

        const DeviceCloseStatus blocked = RunDeviceCloseStateMachine(hooks,policy,report);

        Check(blocked == DeviceCloseStatus::Blocked,
              "G1-e 索引未排空时关闭必须 Blocked（不得退化为 Error）");
        Check(report.stage == DeviceCloseStage::DrainUseIndex,
              "G1-e 阻塞阶段必须如实报告 DrainUseIndex");
        Check(report.use_index_leases == 1u,
              "G1-e 必须带出未释放的索引租约数");
        Check(!report.reason.IsEmpty(), "G1-e Blocked 必须有可追溯原因");
        Check(!hooks.dependents_destroyed && !hooks.device_destroyed,
              "G1-e Blocked 不得销毁依赖或设备");
        Check(hooks.dependents_calls == 0,
              "G1-e DestroyDependents 一次都不得被调用");

        // 租约释放后重试：同一状态机必须能推进到终态，且顺序正确。
        hooks.drain_fail = false;

        const DeviceCloseStatus closed = RunDeviceCloseStateMachine(hooks,policy,report);

        Check(closed == DeviceCloseStatus::Closed, "G1-e 租约释放后重试必须成功");
        Check(hooks.drain_done && hooks.dependents_destroyed && hooks.device_destroyed,
              "G1-e 重试必须依次完成排空/拆依赖/拆设备");
        Check(hooks.drain_calls == 2, "G1-e 每次 Close 都必须重新检查索引");
    }

    // ── G1-g：排空失败必须发生在任何退休/清域之前（零副作用）───────────────
    void TestDrainBlockedBeforeRetirementHasNoSideEffects()
    {
        FakeCloseHooks hooks;
        DeviceClosePolicy policy;
        DeviceCloseReport report;

        hooks.drain_fail = true;

        Check(RunDeviceCloseStateMachine(hooks,policy,report) == DeviceCloseStatus::Blocked,
              "G1-g 前置：索引未排空必须 Blocked");
        Check(!report.resources_retired && !report.domains_closed,
              "G1-g 排空失败前不得退休资源或清域");
        Check(hooks.retire_calls == 0,
              "G1-g RetireResources 一次都不得被调用");
        Check(!report.dependents_destroyed && !hooks.dependents_destroyed,
              "G1-g Blocked 不得拆除依赖");

        hooks.drain_fail = false;

        Check(RunDeviceCloseStateMachine(hooks,policy,report) == DeviceCloseStatus::Closed,
              "G1-g 租约释放后重试必须成功");
        Check(report.resources_retired && report.domains_closed,
              "G1-g 重试后退休/清域必须完成");
        Check(hooks.retire_calls == 1, "G1-g 资源只能退休一次");
        Check(hooks.dependents_calls == 1, "G1-g 依赖只能销毁一次");
    }

    // ── G1-h：预检门只排空 CPU 访问者，不退休/不清域/不拆依赖 ──────────────
    void TestPrepareGateOnlyDrainsUseIndex()
    {
        FakeCloseHooks hooks;
        DeviceClosePolicy policy;
        DeviceCloseReport report;

        policy.prepare_gate_only = true;

        Check(RunDeviceCloseStateMachine(hooks,policy,report) == DeviceCloseStatus::GatePrepared,
              "G1-h 预检门成功必须报告 GatePrepared（非终态）");
        Check(!report.IsTerminalSuccess(),
              "G1-h 预检门不得被当成设备已关闭");
        Check(report.quiesce_proven == false,
              "G1-h 预检不得声称已通过 GPU 静默点");
        Check(report.use_index_gate_drained,
              "G1-h 必须标记索引门已完成");
        Check(hooks.drain_done, "G1-h 必须真的排空索引");
        Check(hooks.retire_calls == 0 && hooks.dependents_calls == 0 && !hooks.device_destroyed,
              "G1-h 预检门不得退休、拆依赖或拆设备");
        Check(!report.resources_retired && !report.domains_closed,
              "G1-h 预检门不得标记资源/域已完成");

        // 预检门失败同样必须零副作用。
        FakeCloseHooks failing;
        DeviceCloseReport blocked;
        failing.drain_fail = true;

        Check(RunDeviceCloseStateMachine(failing,policy,blocked) == DeviceCloseStatus::Blocked,
              "G1-h 预检门排空失败必须 Blocked");
        Check(failing.retire_calls == 0 && failing.dependents_calls == 0,
              "G1-h 预检门失败不得产生任何销毁副作用");
    }

    // ── G1-i：预检完成后的完整关闭仍必须真实静默，且只跳过索引排空 ──────────
    void TestFullCloseStillQuiescesAfterPreparedGate()
    {
        FakeCloseHooks hooks;
        DeviceClosePolicy preflight;
        DeviceCloseReport prepared;

        preflight.prepare_gate_only = true;

        Check(RunDeviceCloseStateMachine(hooks, preflight, prepared) ==
                  DeviceCloseStatus::GatePrepared,
              "G1-i 前置：预检门必须报告 GatePrepared");
        Check(hooks.quiesce_calls == 0, "G1-i 预检不得进入 GPU 静默点");

        // 同一设备上的完整关闭：静默必须真实发生，索引排空不重复。
        const int drain_calls_before = hooks.drain_calls;

        hooks.gate_done_state = true;

        DeviceClosePolicy full;
        DeviceCloseReport closed;

        Check(RunDeviceCloseStateMachine(hooks, full, closed) == DeviceCloseStatus::Closed,
              "G1-i 预检之后完整关闭必须成功");
        Check(hooks.quiesce_calls == 1,
              "G1-i 完整关闭必须执行一次真实静默（预检不能代替）");
        Check(closed.quiesce_proven,
              "G1-i 报告必须带上独立的静默事实");
        Check(closed.use_index_gate_drained,
              "G1-i 报告必须保留索引门已完成的事实");
        Check(hooks.drain_calls == drain_calls_before,
              "G1-i 预检已排空时不得重复排空索引");
        Check(hooks.retire_calls == 1 && hooks.dependents_calls == 1,
              "G1-i 退休与拆依赖各一次");
    }

    // ── G1-f：其它 post-quiesce 阶段失败仍必须是 Error（语义不得放宽）──────
    void TestNonIndexPostQuiesceFailureStaysError()
    {
        FakeCloseHooks hooks;
        DeviceClosePolicy policy;
        DeviceCloseReport report;

        hooks.retire_fail = true;

        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        Check(status == DeviceCloseStatus::Error,
              "G1-f 资源退休失败必须仍报告 Error");
        Check(report.stage == DeviceCloseStage::RetireResources,
              "G1-f 失败阶段必须是 RetireResources");
        Check(!hooks.dependents_destroyed && !hooks.device_destroyed,
              "G1-f Error 不得继续销毁依赖或设备");
    }

    // ── G1-k：静默被新提交作废 ⇒ 退休前必须 Blocked（旧证明不可用）──────────
    void TestStaleQuiesceBlocksRetirement()
    {
        FakeCloseHooks hooks;
        DeviceClosePolicy policy;
        DeviceCloseReport report;

        hooks.quiesce_stale = true;

        const DeviceCloseStatus status = RunDeviceCloseStateMachine(hooks,policy,report);

        Check(status == DeviceCloseStatus::Blocked,
              "G1-k 静默证明失效必须 Blocked");
        Check(report.stage == DeviceCloseStage::RetireResources,
              "G1-k 必须在退休阶段之前拦截");
        Check(!report.quiesce_proven,
              "G1-k 失效的静默不得继续报告为已证明");
        Check(hooks.retire_calls == 0,
              "G1-k 证明失效时 RetireResources 一次都不得被调用");
        Check(!hooks.dependents_destroyed && !hooks.device_destroyed,
              "G1-k 不得销毁依赖或设备");

        hooks.quiesce_stale = false;

        Check(RunDeviceCloseStateMachine(hooks,policy,report) == DeviceCloseStatus::Closed,
              "G1-k 重新静默后重试必须成功");
        Check(hooks.retire_calls == 1, "G1-k 重试后资源只能退休一次");
    }

    // ── G1-j：退休期封门必须先于拆依赖；封门失败可重试且零销毁 ──────────────
    void TestSealBeforeDependents()
    {
        FakeCloseHooks hooks;
        DeviceClosePolicy policy;
        DeviceCloseReport report;

        hooks.seal_fail = true;

        Check(RunDeviceCloseStateMachine(hooks,policy,report) == DeviceCloseStatus::Blocked,
              "G1-j 退休期封门失败必须 Blocked（可重试）");
        Check(report.stage == DeviceCloseStage::SealUseIndex,
              "G1-j 阻塞阶段必须是 SealUseIndex");
        Check(report.use_index_leases == 2u,
              "G1-j 必须带出未排空的管理访问数");
        Check(!hooks.dependents_destroyed && !hooks.device_destroyed,
              "G1-j 封门失败不得销毁依赖或设备");
        Check(hooks.dependents_calls == 0,
              "G1-j 封门前 DestroyDependents 一次都不得被调用");
        Check(report.resources_retired && report.domains_closed,
              "G1-j 封门前退休/清域已经完成（重试不得重复）");

        hooks.seal_fail = false;

        Check(RunDeviceCloseStateMachine(hooks,policy,report) == DeviceCloseStatus::Closed,
              "G1-j 访问者退出后重试必须成功");
        Check(hooks.seal_done && hooks.dependents_destroyed && hooks.device_destroyed,
              "G1-j 封门/拆依赖/拆设备必须依次完成");
        Check(hooks.dependents_calls == 1, "G1-j 依赖只能销毁一次");
    }

    // ── G1-c：所有者确认丢弃后必须可以关闭，且恰好一次 ────────────────────
    void TestDiscardThenCloseSucceeds()
    {
        GraphicsContext graphics(nullptr);

        ResourceUseSet set;
        CommandOwner owner{};

        if (!Check(BeginRecordingUnit(set, owner, 9003u), "G1-c 命令单元必须进入录制"))
            return;

        Check(graphics.Close().status == DeviceCloseStatus::Blocked,
              "G1-c 前置：仍有录制时必须 Blocked");

        Check(set.RequestDiscard("close-gate-discard").Ok(), "G1-c 丢弃请求必须被受理");
        Check(set.ConfirmDiscard(owner, "close-gate-discard").Ok(),
              "G1-c 丢弃必须由命令所有者确认");

        const DeviceCloseReport closed = graphics.Close();

        Check(closed.IsTerminalSuccess(), "G1-c 所有者没收后关闭必须成功");
        Check(graphics.IsClosed(), "G1-c 成功后必须标记为已关闭");

        // 再次 Close 必须幂等返回既有报告，不得重复执行关闭序列。
        const DeviceCloseReport again = graphics.Close();
        Check(again.IsTerminalSuccess(), "G1-c 重复关闭必须幂等成功");
        Check(graphics.IsClosed(), "G1-c 重复关闭不得改变已关闭状态");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferCloseGate"));

    TestRecordingUnitBlocksClose();
    TestRecordedUnitBlocksClose();
    TestDiscardThenCloseSucceeds();
    TestPendingCredentialBookBlocksClose();
    TestUseIndexDrainBlocksBeforeDependents();
    TestSealBeforeDependents();
    TestStaleQuiesceBlocksRetirement();
    TestDrainBlockedBeforeRetirementHasNoSideEffects();
    TestPrepareGateOnlyDrainsUseIndex();
    TestFullCloseStillQuiescesAfterPreparedGate();
    TestNonIndexPostQuiesceFailureStaysError();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestBufferCloseGate: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestBufferCloseGate: %d 项全部通过 ===", g_passed);
    return 0;
}
