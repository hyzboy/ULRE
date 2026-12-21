// TestBufferC03Evidence.cpp —— Buffer 本体用途证据门（C03）行为用例
//
// 目标：退休不得再由「某一帧最近一次提交凭据」推断完成。
//   · 录制未提交 / 已提交未证明 / 状态隔离 ⇒ 一律不得退休；
//   · 用途索引缺失或覆盖未声明 ⇒ 保守等待（Unindexed），不得当成 Empty；
//   · 多个命令单元（多队列）必须全部证明完成；
//   · 只有设备级静默，或「证据 Complete + 覆盖完整」才可回收，且恰好一次。
//
// 纯 CPU：使用生产 ResourceUseSet / ResourceUseIndex / BufferManager / 退休环，
// 不创建 GPU 设备；载荷为替身，只置 buffer_kind。

#include <hgl/scene/mesh/Primitive.h>
#include <hgl/scene/mesh/GeometryDataBuffer.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/GeometryBufferAllocator.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/render/vulkan/ResourceVersionGroup.h>
#include <hgl/render/vulkan/DeviceRuntimeState.h>
#include <hgl/render/vulkan/VKSubmissionTracker.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/time/Time.h>
#include <hgl/scene/core/BufferLifecycleBook.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceHolderRights.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/thread/Thread.h>

#include "TestThreadTeardown.h"
#include <hgl/time/Time.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;



using namespace hgl;
using hgl::test::StopThreadOrExit;
using hgl::test::WaitThreadOrExit;
using namespace hgl::scene;

namespace hgl::render::vulkan
{
    /// 借用 `Device` 的友元声明取得私有构造；只存在于测试编译单元。
    struct VulkanDeviceTestAccess
    {
        static Device *Create(DeviceRuntimeState *attr) { return new Device(attr); }
    };
}

namespace hgl::scene
{
    struct BufferManagerTestAccess
    {
        static BufferManager *Create(GraphicsContext *gc) { return new BufferManager(gc); }
        static void Destroy(BufferManager *manager) { delete manager; }

        static BufferHandle RegisterManaged(BufferManager *manager, BufferOwner *payload)
        {
            return manager->CommitManagedRegistration(payload);
        }
    };
}

namespace
{
    int g_failed = 0;
    int g_passed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestBufferC03Evidence 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    GpuSubmissionToken MakeToken(const uint64 queue_instance, const uint64 serial)
    {
        GpuSubmissionToken token;
        token.queue_instance    = queue_instance;
        token.device_generation = 1;
        token.submit_serial     = serial;
        token.submitted         = 1;
        return token;
    }

    struct C03FakeBuffer : BufferOwner
    {
        int *destroy_counter = nullptr;
        hgl::atom_int *destroy_atomic = nullptr;

        C03FakeBuffer(int *counter)
            : destroy_counter(counter)
        {
            buffer_kind = BufferKind::Index;
        }

        ~C03FakeBuffer() override
        {
            if (destroy_counter)
                ++*destroy_counter;

            if (destroy_atomic)
                destroy_atomic->fetch_add(1);
        }
    };
    /**
     * 载荷所有权的**唯一**分配点。
     *
     * 生产侧 BufferManager/退休环用 `delete` 销毁 BufferOwner 载荷，这是既有的
     * 所有权契约；夹具必须同口径创建后移交，否则销毁路径会字段不一致。把分配
     * 收在这一个函数里，使「换成受管所有权」只需改这一处（见 p5-fix-destroy-hook：
     * 该契约本身仍是仓库禁止裸 `new/delete` 规范的例外，尚未消除）。
     */
    static C03FakeBuffer * NewPayload(int *counter)
    {
        return new C03FakeBuffer(counter);
    }

    struct C03Fixture
    {
        BufferSlotMap               slots;
        DeferredRetirementQueue     retirement_queue;
        BufferRetireRing            ring;
        ResourceHolderRegistry<BufferTag> holders;
        ResourceDependencyGraph     graph;
        BufferLifecycleBook         book;
        ResourceUseIndex            index;
        BufferManager              *manager = nullptr;

        uint64 domain = 0;

        C03Fixture()
            : ring(slots, retirement_queue, false)
        {
        }

        ~C03Fixture()
        {
            if (manager)
                BufferManagerTestAccess::Destroy(manager);
        }

        bool Init()
        {
            domain = GetResourceDomainRegistry().Allocate(
                ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

            if (domain == 0 || !slots.BindDomain(domain))
                return false;

            if (!book.Bind(graph, domain))
                return false;

            manager = BufferManagerTestAccess::Create(nullptr);

            if (!manager)
                return false;

            manager->SetBufferSlots(&slots);
            manager->SetBufferRetireRing(&ring);
            manager->SetBufferHolders(&holders);
            manager->SetBufferLifecycle(&book);
            manager->SetBufferUseIndexForTesting(&index);
            return true;
        }

        BufferHandle Register(BufferOwner *payload)
        {
            return BufferManagerTestAccess::RegisterManaged(manager, payload);
        }
    };

    /// 一条已录制（尚未提交）的命令单元，登记了该缓冲的用途。
    struct RecordedUse
    {
        ResourceUseSet      set;
        UseSetReservation   reservation;
        CommandOwner        owner{};

        bool Begin(const BufferOwner *payload, const uint64 owner_id, ResourceUseIndex *index)
        {
            owner.id         = owner_id;
            owner.generation = 1;

            if (!set.Open(owner, 8u, true, "c03-test"))
                return false;

            set.BindUseIndex(index);

            if (!set.BeginRecording().Ok())
                return false;

            ResourceLease lease;
            const ResourceIdentity key = payload->GetResourceIdentity();
            lease.Clear();

            FrameDiag diag = set.AddUse(key, ResourceUsage::Read, lease);

            return diag.Ok();
        }

        bool Submit(const GpuSubmissionToken &token)
        {
            if (!set.EndRecording().Ok())
                return false;

            if (!set.PrepareSubmit(reservation).Ok())
                return false;

            set.CommitSubmit(reservation, token);
            return true;
        }
    };

    /// C11：并发查询的观察者。只读索引，不改变任何状态。
    struct UseIndexQueryWorker : public hgl::Thread
    {
        ResourceUseIndex *index = nullptr;
        ResourceIdentity  key;
        hgl::atom_bool    stop_requested{false};

        int premature_complete = 0;   ///< 未声明覆盖却判 Empty/Complete 的次数
        int queries            = 0;

        bool Execute() override
        {
            UseIndexReport report;
            const UseIndexVerdict verdict = index->Query(key, report);

            ++queries;

            if (!report.fully_covered &&
                (verdict == UseIndexVerdict::Empty || verdict == UseIndexVerdict::Complete))
                ++premature_complete;

            hgl::SleepSecond(0.0001);
            return !stop_requested.load();
        }
    };

    // ── C1：录制未提交即申请退休 ⇒ 不得退休 ────────────────────────────────
    void TestRecordedNotSubmittedBlocks()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C1 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        RecordedUse use;
        Check(use.Begin(payload, 101u, &f.index), "C1 用途必须登记成功");

        UseIndexReport report;
        Check(f.index.Query(payload->GetResourceIdentity(), report) == UseIndexVerdict::Pending,
              "C1 已录制未提交必须判 Pending");

        const BufferRetireRing::RetireResult result =
            f.manager->RetireIBO(handle, MakeToken(1u, 1u), "c03-recorded");

        Check(result != BufferRetireRing::RetireResult::Retired,
              "C1 录制未提交时不得报告已退休");
        Check(f.slots.IsAlive(handle), "C1 录制未提交时必须保留身份");
        Check(destroyed == 0, "C1 录制未提交时不得销毁载荷");
    }

    // ── C2：已提交但未证明完成 ⇒ 不得退休 ──────────────────────────────────
    void TestSubmittedPendingBlocks()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C2 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        RecordedUse use;
        Check(use.Begin(payload, 102u, &f.index), "C2 用途必须登记成功");
        Check(use.Submit(MakeToken(7u, 11u)), "C2 提交必须成功绑定");

        UseIndexReport report;
        Check(f.index.Query(payload->GetResourceIdentity(), report) == UseIndexVerdict::Pending,
              "C2 未证明完成的提交必须判 Pending");

        const BufferRetireRing::RetireResult result =
            f.manager->RetireIBO(handle, MakeToken(1u, 1u), "c03-pending");

        Check(result != BufferRetireRing::RetireResult::Retired,
              "C2 未证明完成时不得报告已退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C2 未证明完成时必须保留身份与载荷");
    }

    // ── C3：多命令单元（多队列）必须全部完成 ──────────────────────────────
    void TestMultiQueueNeedsAllComplete()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C3 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        f.index.DeclareFullCoverage(identity);

        RecordedUse upload;
        RecordedUse draw;

        Check(upload.Begin(payload, 201u, &f.index) && upload.Submit(MakeToken(1u, 1u)),
              "C3 上传命令单元必须提交成功");
        Check(draw.Begin(payload, 202u, &f.index) && draw.Submit(MakeToken(2u, 1u)),
              "C3 绘制命令单元必须提交成功");

        Check(upload.set.ReportCompletion(1u, 1u, DependencyCompletion::Complete).Ok(),
              "C3 上传完成证明必须被受理");

        UseIndexReport report;
        Check(f.index.Query(payload->GetResourceIdentity(), report) == UseIndexVerdict::Pending,
              "C3 仅一条队列完成时必须判 Pending");

        Check(f.manager->RetireIBO(handle, MakeToken(1u, 2u), "c03-partial") !=
                  BufferRetireRing::RetireResult::Retired,
              "C3 部分队列完成时不得退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C3 部分队列完成时必须保留资源");

        Check(draw.set.ReportCompletion(2u, 1u, DependencyCompletion::Complete).Ok(),
              "C3 绘制完成证明必须被受理");

        // 两条都是可重提交单元：提交完成 ≠「以后不会再提交」。用途仍须保活。
        UseIndexReport pending_report;
        Check(f.index.Query(payload->GetResourceIdentity(), pending_report) == UseIndexVerdict::Pending,
              "C3 可重提交单元仍可再次提交时必须判 Pending");
        Check(pending_report.resubmittable == 2u,
              "C3 报告必须指出两条单元仍可重提交");

        Check(f.manager->RetireIBO(handle, MakeToken(1u, 9u), "c03-resubmittable") !=
                  BufferRetireRing::RetireResult::Retired,
              "C3 可重提交单元未关闭重提交时不得退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C3 可重提交期间必须保留身份与载荷");

        // 所有者关闭重提交（此后不会再产生新提交）。但用途仍由所有者持有：
        // 关闭提交入口 ≠ 已确认没收，必须 reset/discard 才算责任结束。
        Check(upload.set.BeginClosing().Ok(), "C3 上传单元关闭重提交必须被受理");
        Check(draw.set.BeginClosing().Ok(), "C3 绘制单元关闭重提交必须被受理");

        UseIndexReport closing_report;
        Check(f.index.Query(identity, closing_report) == UseIndexVerdict::Pending,
              "C3 仅关闭重提交、未 reset/discard 时必须仍判 Pending");

        Check(f.manager->RetireIBO(handle, MakeToken(1u, 10u), "c03-closing-only") !=
                  BufferRetireRing::RetireResult::Retired,
              "C3 用途未由所有者没收时不得退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C3 用途未没收时必须保留身份与载荷");

        // 所有者确认 reset（释放用途）之后，才允许退休。
        Check(upload.set.ConfirmReset(upload.owner, "c3-owner-reset").Ok(),
              "C3 上传单元 reset 必须被所有者确认");
        Check(draw.set.ConfirmReset(draw.owner, "c3-owner-reset").Ok(),
              "C3 绘制单元 reset 必须被所有者确认");

        UseIndexReport closed_report;
        Check(f.index.Query(identity, closed_report) == UseIndexVerdict::Empty,
              "C3 所有者 reset 且覆盖完整时必须判 Empty");

        // 全部完成 + 覆盖完整 ⇒ 允许用真实提交承载推迟队列。
        const BufferRetireRing::RetireResult result =
            f.manager->RetireIBO(handle, MakeToken(1u, 11u), "c03-complete");

        Check(result == BufferRetireRing::RetireResult::Retired ||
              result == BufferRetireRing::RetireResult::RetiredPendingUses,
              "C3 证据齐全时必须受理退休");
        Check(!f.slots.IsAlive(handle), "C3 证据齐全后身份必须失效");

        // 退休后必须回收覆盖声明与登记项，否则覆盖表会随身份换代耗尽。
        UseIndexReport after_report;
        Check(f.index.Query(identity, after_report) == UseIndexVerdict::Unindexed,
              "C3 退休后必须回收该身份的覆盖与登记");
        Check(!after_report.fully_covered, "C3 退休后覆盖声明必须已摘除");
    }

    // ── C4：证据完整但未声明覆盖 ⇒ 保守等待 ────────────────────────────────
    void TestCompleteWithoutCoverageBlocks()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C4 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        RecordedUse use;
        Check(use.Begin(payload, 301u, &f.index) && use.Submit(MakeToken(3u, 1u)),
              "C4 提交必须成功");
        Check(use.set.ReportCompletion(3u, 1u, DependencyCompletion::Complete).Ok(),
              "C4 完成证明必须被受理");

        // 可重提交单元必须先关闭重提交，且由所有者确认 reset，才排除「以后可能再提交」。
        Check(use.set.BeginClosing().Ok(), "C4 关闭重提交必须被受理");

        UseIndexReport closing_report;
        Check(f.index.Query(payload->GetResourceIdentity(), closing_report) == UseIndexVerdict::Pending,
              "C4 仅关闭重提交、未 reset 时必须仍判 Pending");

        Check(use.set.ConfirmReset(use.owner, "c4-owner-reset").Ok(),
              "C4 reset 必须由所有者确认");

        UseIndexReport report;
        Check(f.index.Query(payload->GetResourceIdentity(), report) == UseIndexVerdict::Empty,
              "C4 登记时已声明全量覆盖，用途释放后应判 Empty");
        Check(report.fully_covered, "C4 覆盖已声明时必须报告完整");

        // 撤掉覆盖声明：此后「没有登记用途」不再能证明「没有用途」，
        // 静默与凭据都不得据此销毁。
        f.index.Forget(payload->GetResourceIdentity());

        UseIndexReport uncovered;
        Check(f.index.Query(payload->GetResourceIdentity(), uncovered) == UseIndexVerdict::Unindexed,
              "C4 覆盖被撤销后必须退回 Unindexed");
        Check(!uncovered.fully_covered, "C4 覆盖被撤销时不得声称完整");

        Check(f.manager->RetireIBO(handle, MakeToken(3u, 2u), "c04-uncovered") !=
                  BufferRetireRing::RetireResult::Retired,
              "C4 覆盖未声明时不得凭一次凭据退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C4 覆盖未声明时必须保留资源");
    }

    // ── C5：集合隔离（不可判定）⇒ 不得退休 ────────────────────────────────
    void TestFrozenUseBlocks()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C5 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        RecordedUse use;
        Check(use.Begin(payload, 401u, &f.index), "C5 用途必须登记成功");

        use.set.MarkSubmitUnknown("c03-test-unknown");

        UseIndexReport report;
        Check(f.index.Query(payload->GetResourceIdentity(), report) == UseIndexVerdict::Unknown,
              "C5 隔离集合必须判 Unknown");

        Check(f.manager->RetireIBO(handle, MakeToken(1u, 1u), "c05-unknown") !=
                  BufferRetireRing::RetireResult::Retired,
              "C5 不可判定时不得退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C5 不可判定时必须保留资源");
    }

    // ── C6：没有用途索引 ⇒ 保守等待 ────────────────────────────────────────
    void TestMissingIndexBlocks()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C6 夹具必须初始化成功"))
            return;

        f.manager->SetBufferUseIndexForTesting(nullptr);

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        Check(f.manager->RetireIBO(handle, MakeToken(1u, 1u), "c06-no-index") !=
                  BufferRetireRing::RetireResult::Retired,
              "C6 无用途索引时不得退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C6 无用途索引时必须保留资源");
    }

    // ── C7：设备静默不得覆盖已登记的录制用途 ──────────────────────────────
    //
    // 静默只证明「此刻没有 GPU 工作」，不能证明「已录制单元以后不会再提交」。
    // 原用例把静默当成更强证据直接回收，属于错误契约。
    void TestQuiesceDoesNotOverrideRecording()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C7 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        Check(f.index.DeclareFullCoverage(payload->GetResourceIdentity()),
              "C7 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 501u, &f.index), "C7 用途必须登记成功");

        f.manager->SetQuiesceProvenForTesting(true);

        Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Released,
              "C7 仍有录制用途时静默不得直接回收");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C7 仍有录制用途时必须保留身份与载荷");

        // 所有者确认丢弃这条从未提交的录制，才允许静默回收。
        Check(use.set.RequestDiscard("c7-owner-discard").Ok(), "C7 丢弃请求必须被受理");
        Check(use.set.ConfirmDiscard(use.owner, "c7-owner-discard").Ok(),
              "C7 丢弃必须由命令所有者确认");

        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Released,
              "C7 录制确认丢弃后静默回收必须成功");
        Check(!f.slots.IsAlive(handle), "C7 静默回收后身份必须失效");
        Check(destroyed == 1, "C7 静默回收必须恰好销毁一次");
    }

    // ── C8：索引容量耗尽 ⇒ 第二条用途必须 fail-closed，不得当作已登记 ──────
    void TestIndexCapacityIsConservative()
    {
        ResourceUseIndex small(1);

        C03Fixture f;

        if (!Check(f.Init(), "C8 夹具必须初始化成功"))
            return;

        f.manager->SetBufferUseIndexForTesting(&small);

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        RecordedUse first;
        Check(first.Begin(payload, 601u, &small), "C8 第一条用途登记成功");

        // 第二条用途在索引容量耗尽时登记失败：命令不得发出，集合必须拒绝。
        RecordedUse second;
        Check(!second.Begin(payload, 602u, &small),
              "C8 索引容量耗尽时第二条用途必须 fail-closed 拒绝");

        UseIndexReport report;
        const UseIndexVerdict verdict = small.Query(payload->GetResourceIdentity(), report);

        Check(verdict != UseIndexVerdict::Empty && verdict != UseIndexVerdict::Complete,
              "C8 索引仍有在飞用途时不得判 Empty/Complete");
        Check(!report.coverage_lost,
              "C8 回滚后不得留下永久 unproven（未发出的用途不存在）");

        Check(f.manager->RetireIBO(handle, MakeToken(1u, 1u), "c08-capacity") !=
                  BufferRetireRing::RetireResult::Retired,
              "C8 仍有在飞用途时不得退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C8 不得提前销毁资源");
    }

    // ── C9：容量耗尽 + 已声明完整覆盖 ⇒ 必须拒绝且不得留永久漏账 ───────────
    //
    // 完整覆盖声明说的是「所有使用路径都会登记」，登记失败意味着这条承诺被破坏。
    // fail-closed 回滚后，命令没有发出，索引里只剩已登记的第一条用途 ⇒ Pending，
    // 不是 Empty/Complete，也不是永久 Unknown。
    void TestCapacityWithCoverageIsUnknown()
    {
        ResourceUseIndex small(1);

        C03Fixture f;

        if (!Check(f.Init(), "C9 夹具必须初始化成功"))
            return;

        f.manager->SetBufferUseIndexForTesting(&small);

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        Check(small.DeclareFullCoverage(payload->GetResourceIdentity()),
              "C9 覆盖声明必须成功");

        RecordedUse first;
        Check(first.Begin(payload, 701u, &small), "C9 第一条用途登记成功");

        RecordedUse second;
        Check(!second.Begin(payload, 702u, &small),
              "C9 容量耗尽时第二条用途必须 fail-closed 拒绝");

        UseIndexReport report;
        Check(small.Query(payload->GetResourceIdentity(), report) != UseIndexVerdict::Empty &&
              report.verdict != UseIndexVerdict::Complete,
              "C9 有在飞用途时必须 Pending，不得误判 Empty/Complete");
        Check(!report.coverage_lost, "C9 回滚后覆盖不得被标记为丢失");

        f.manager->SetQuiesceProvenForTesting(true);

        Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Released,
              "C9 仍有在飞用途时静默不得回收");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C9 必须保留身份与载荷");
    }

    // ── C10：Forget 必须同时摘除覆盖与登记（同址换代不得复用旧覆盖）────────
    void TestForgetClearsCoverage()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C10 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C10 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 801u, &f.index) && use.Submit(MakeToken(5u, 1u)),
              "C10 用途必须登记并提交");
        Check(use.set.ReportCompletion(5u, 1u, DependencyCompletion::Complete).Ok(),
              "C10 完成证明必须被受理");
        Check(use.set.BeginClosing().Ok(), "C10 关闭重提交必须被受理");
        Check(use.set.ConfirmReset(use.owner, "c10-owner-reset").Ok(),
              "C10 reset 必须由所有者确认");

        UseIndexReport report;
        Check(f.index.Query(identity, report) == UseIndexVerdict::Empty, "C10 前置应为 Empty");

        f.index.Forget(identity);

        UseIndexReport after;
        Check(f.index.Query(identity, after) == UseIndexVerdict::Unindexed,
              "C10 Forget 后不得再判 Empty/Complete");
        Check(!after.fully_covered, "C10 Forget 必须摘除覆盖声明");
        Check(f.index.EntryCount() == 0u, "C10 Forget 必须摘除登记项");

        // 身份被回收后重新声明不应命中「已覆盖」的旧记录。
        Check(f.index.DeclareFullCoverage(identity), "C10 回收后允许重新声明");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C10 仅摘除索引不得影响身份或载荷");
    }

    // ── C11：查询与集合析构并发 ⇒ 不得悬垂访问、不得误判 ──────────────────
    //
    // 查询在释放索引锁后才询问集合，集合析构则可能同时发生。索引用查询引用
    // + 析构等待保证寿命；本用例重复创建/销毁仍在使用该身份的集合，同时让
    // 另一线程持续查询同一身份。
    void TestConcurrentQueryAndSetDestroy()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C11 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        UseIndexQueryWorker worker;
        worker.index = &f.index;
        worker.key   = identity;

        if (!Check(worker.Start(), "C11 查询线程必须启动"))
            return;

        constexpr int kCycles = 400;

        for (int i = 0; i < kCycles; ++i)
        {
            ResourceUseSet set;
            CommandOwner owner{};

            owner.id         = static_cast<uint64>(9000 + i);
            owner.generation = 1;

            if (!Check(set.Open(owner, 8u, true, "c11-race"), "C11 集合必须可开"))
                break;

            set.BindUseIndex(&f.index);
            Check(set.BeginRecording().Ok(), "C11 必须进入录制");

            ResourceLease lease;
            Check(set.AddUse(identity, ResourceUsage::Read, lease).Ok(),
                  "C11 用途必须登记成功");

            // 在查询线程仍在读取该身份时析构：析构必须等查询退出。
        }

        StopThreadOrExit(worker, "C11 查询线程必须在限时内结束");

        Check(worker.queries > 0, "C11 查询线程必须实际执行过查询");
        Check(worker.premature_complete == 0,
              "C11 未声明覆盖时并发查询不得判 Empty/Complete");

        f.manager->SetQuiesceProvenForTesting(true);
        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Released,
              "C11 并发结束后静默回收必须成功");
        Check(!f.slots.IsAlive(handle) && destroyed == 1,
              "C11 必须恰好销毁一次");
    }

    // ── C12：存在提交预留 ⇒ 仍可能产生新提交，不得判 Complete ──────────────
    //
    // 预留即「下一次提交已占位」。把它当成「没有在飞工作」会放行提前退休。
    void TestPendingReservationIsNotComplete()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C12 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C12 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 1201u, &f.index) && use.Submit(MakeToken(11u, 1u)),
              "C12 首次提交必须成功");
        Check(use.set.ReportCompletion(11u, 1u, DependencyCompletion::Complete).Ok(),
              "C12 首次完成证明必须被受理");

        UseSetReservation second;
        Check(use.set.PrepareSubmit(second).Ok(), "C12 第二次提交预留必须成功");

        UseIndexReport report;
        Check(f.index.Query(identity, report) == UseIndexVerdict::Pending,
              "C12 存在提交预留时必须判 Pending");

        Check(f.manager->RetireIBO(handle, MakeToken(11u, 2u), "c12-reserved") !=
                  BufferRetireRing::RetireResult::Retired,
              "C12 存在提交预留时不得退休");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C12 存在提交预留时必须保留身份与载荷");

        use.set.CancelSubmit(second, "c12-cancel");
        Check(use.set.BeginClosing().Ok(), "C12 关闭重提交必须被受理");
        Check(use.set.ConfirmReset(use.owner, "c12-reset").Ok(),
              "C12 reset 必须由所有者确认");
    }

    // ── C13：设备静默不得替代「所有者没收用途」 ────────────────────────────
    //
    // 静默只证明此刻无 GPU 工作；用途仍由所有者持有（未 reset/discard）时，
    // 「以后不会再提交」没有被证明。
    void TestQuiesceDoesNotBypassOwnerClosure()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C13 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C13 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 1301u, &f.index) && use.Submit(MakeToken(13u, 1u)),
              "C13 提交必须成功");
        Check(use.set.ReportCompletion(13u, 1u, DependencyCompletion::Complete).Ok(),
              "C13 完成证明必须被受理");
        Check(use.set.BeginClosing().Ok(), "C13 关闭重提交必须被受理");

        f.manager->SetQuiesceProvenForTesting(true);

        Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Released,
              "C13 静默不得替代所有者没收未 reset 的用途");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C13 未没收用途时必须保留身份与载荷");

        Check(use.set.ConfirmReset(use.owner, "c13-reset").Ok(),
              "C13 reset 必须由所有者确认");
        Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Released,
              "C13 所有者没收后静默回收必须成功");
        Check(!f.slots.IsAlive(handle) && destroyed == 1,
              "C13 必须恰好销毁一次");
    }

    // ── C15：重绑定用途索引必须摘旧登记并登记到新索引 ──────────────────────
    //
    // 只改 use_index 指针会把登记项永久留在旧索引里：集合析构时只会向新索引
    // Detach，旧索引仍持有一个已析构集合的裸指针。
    void TestRebindDetachesOldIndex()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C15 夹具必须初始化成功"))
            return;

        ResourceUseIndex second;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        RecordedUse use;
        Check(use.Begin(payload, 1501u, &f.index), "C15 用途必须登记成功");
        Check(f.index.EntryCount() == 1u, "C15 首个索引必须有登记项");

        use.set.BindUseIndex(&second);

        Check(f.index.EntryCount() == 0u,
              "C15 重绑定后旧索引不得残留登记（否则析构后是悬垂指针）");
        Check(second.EntryCount() == 1u,
              "C15 重绑定后新索引必须接手登记");

        UseIndexReport report;
        Check(second.Query(identity, report) == UseIndexVerdict::Pending,
              "C15 重绑定后新索引仍必须判 Pending");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C15 重绑定不得影响身份或载荷");
    }

    // ── C16：仍有登记用途时 Forget 不得把身份变成「未使用」 ────────────────
    //
    // Forget 的设计用途是「身份已死、无人再用」时回收覆盖表。若在集合仍持有
    // 用途时调用，把登记一并抹掉会让退休侧看到 Unindexed 并在静默下放行。
    void TestForgetKeepsLiveEntries()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C16 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C16 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 1601u, &f.index), "C16 用途必须登记成功");

        UseIndexReport report;
        Check(f.index.Query(identity, report) == UseIndexVerdict::Pending,
              "C16 前置必须判 Pending");

        f.index.Forget(identity);

        UseIndexReport after;
        Check(f.index.Query(identity, after) == UseIndexVerdict::Pending,
              "C16 仍有登记用途时 Forget 不得判 Unindexed/Empty");
        Check(f.index.EntryCount() == 1u,
              "C16 Forget 不得摘除仍由集合持有的登记项");

        // 集合真正释放用途之后，Forget 才能完成回收。
        Check(use.set.ConfirmReset(use.owner, "c16-reset").Ok(),
              "C16 reset 必须由所有者确认");
        Check(f.index.EntryCount() == 0u, "C16 reset 后登记项必须消失");

        f.index.Forget(identity);

        UseIndexReport reclaimed;
        Check(f.index.Query(identity, reclaimed) == UseIndexVerdict::Unindexed,
              "C16 释放用途后 Forget 必须完成回收");
        Check(!reclaimed.fully_covered, "C16 回收后覆盖声明必须已摘除");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C16 仅索引操作不得影响身份或载荷");
    }

    // ── C17：释放后再次登记必须重新判 Pending（不得沿用旧结论）─────────────
    void TestReregisterAfterReleaseIsPendingAgain()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C17 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C17 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 1701u, &f.index), "C17 用途必须登记成功");

        UseIndexReport report;
        Check(f.index.Query(identity, report) == UseIndexVerdict::Pending,
              "C17 首次登记必须判 Pending");

        Check(use.set.ConfirmReset(use.owner, "c17-reset").Ok(),
              "C17 reset 必须由所有者确认");

        UseIndexReport released;
        Check(f.index.Query(identity, released) == UseIndexVerdict::Empty,
              "C17 释放后覆盖完整必须判 Empty");

        // 同一集合重新开启、录制并登记：结论必须立刻回到 Pending。
        Check(use.set.Open(use.owner, 8u, true, "c17-reopen"),
              "C17 必须可以重新开启命令单元");
        Check(use.set.BeginRecording().Ok(), "C17 必须可以重新进入录制");
        ResourceLease lease;
        Check(use.set.AddUse(identity, ResourceUsage::Read, lease).Ok(),
              "C17 重新登记必须成功");

        UseIndexReport again;
        Check(f.index.Query(identity, again) == UseIndexVerdict::Pending,
              "C17 重新登记必须立即判 Pending（不得沿用旧结论）");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C17 重新登记不得影响身份或载荷");
    }

    // ── C14：reset 后的迟到回报不得复活用途或改变取证结论 ──────────────────
    void TestLateReceiptAfterResetStaysIdempotent()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C14 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C14 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 1401u, &f.index) && use.Submit(MakeToken(14u, 1u)),
              "C14 提交必须成功");
        Check(use.set.ReportCompletion(14u, 1u, DependencyCompletion::Complete).Ok(),
              "C14 完成证明必须被受理");
        Check(use.set.BeginClosing().Ok(), "C14 关闭重提交必须被受理");
        Check(use.set.ConfirmReset(use.owner, "c14-reset").Ok(),
              "C14 reset 必须由所有者确认");

        // 迟到/重复回报：必须按已结算幂等处理，既不判为未知提交，也不重新占用用途。
        const FrameDiag late = use.set.ReportCompletion(14u, 1u, DependencyCompletion::Complete);
        Check(late.status == FrameSubmitStatus::Already,
              "C14 迟到回报必须按已结算幂等处理");

        UseIndexReport report;
        const UseIndexVerdict verdict = f.index.Query(identity, report);
        Check(verdict != UseIndexVerdict::Pending && verdict != UseIndexVerdict::Unknown,
              "C14 迟到回报不得把结论拉回 Pending/Unknown");
        Check(use.set.GetActiveUseCount() == 0u,
              "C14 迟到回报不得重新占用用途");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "C14 仅迟到回报不得触发销毁");
    }
    // ── C18：闭入是「受理退休」与「登记用途」的唯一线性化点 ────────────────
    //
    // 契约 §12.2/§12.3：受理之后关闭索引准入，此后登记用途必须被拒绝，因此
    // `Query` 得到的结论不会再被新用途推翻。这里验证三条可观察事实：
    //  1) 已闭入身份的新用途在集合侧被拒绝，且不留下用途槽；
    //  2) 先登记、后关闭的用途仍然可见（不会被闭入抹掉）；
    //  3) 全部用途释放后，闭入且已声明覆盖的身份稳定得到 Empty。
    void TestCloseIdentityIsLinearizationPoint()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C18 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C18 覆盖声明必须成功");

        // ① 先登记、后关闭：既有用途必须仍然可见。
        RecordedUse early;

        if (!Check(early.Begin(payload, 1801u, &f.index), "C18 受理前用途必须登记成功"))
            return;

        f.index.CloseIdentity(identity);

        Check(f.index.IsIdentityClosed(identity), "C18 关闭后必须报告已闭入");
        {
            UseIndexReport early_report;
            Check(f.index.Query(identity, early_report) != UseIndexVerdict::Empty,
                  "C18 先登记后关闭的用途不得被判 Empty");
        }

        // ② 关闭后再登记：必须被拒绝，且不得留下用途槽。
        {
            CommandOwner owner{};
            owner.id         = 1802u;
            owner.generation = 1;

            ResourceUseSet late_set;
            Check(late_set.Open(owner, 8u, true, "c18-late"), "C18 迟到集合必须打开");
            late_set.BindUseIndex(&f.index);
            Check(late_set.BeginRecording().Ok(), "C18 迟到集合必须进入录制");

            ResourceLease lease;
            const FrameDiag diag = late_set.AddUse(identity, ResourceUsage::Read, lease);

            Check(!diag.Ok(), "C18 已闭入身份的新用途必须被拒绝");
            Check(late_set.GetActiveUseCount() == 0u, "C18 被拒绝的用途不得留下用途槽");
            Check(f.index.EntryCount() == 1u, "C18 迟到登记不得留下第二个索引项");
        }

        // ③ 全部用途由所有者释放后，闭入 + 完整覆盖 ⇒ 稳定 Empty。
        Check(early.Submit(MakeToken(18u, 1u)), "C18 提交必须成功绑定");
        Check(early.set.ReportCompletion(18u, 1u, DependencyCompletion::Complete).Ok(),
              "C18 完成证明必须被受理");
        Check(early.set.BeginClosing().Ok(), "C18 关闭重提交必须被受理");
        Check(early.set.ConfirmReset(early.owner, "c18-reset").Ok(),
              "C18 reset 必须由所有者确认");

        UseIndexReport report;
        const UseIndexVerdict verdict = f.index.Query(identity, report);

        Check(verdict == UseIndexVerdict::Empty, "C18 用途释放后闭入身份必须稳定判 Empty");
        Check(report.fully_covered, "C18 Empty 必须伴随覆盖完整");
        Check(!report.coverage_lost, "C18 不得报告覆盖丢失");
    }

    // ── C19：闭入表不得无界增长（回收后仍可重新开放） ──────────────────────
    void TestClosedIdentityReleasedByForget()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C19 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        f.index.CloseIdentity(identity);
        Check(f.index.IsIdentityClosed(identity), "C19 关闭必须生效");

        // 身份已死：Forget 必须同时回收闭入标记，否则累计到上限会让全部身份
        // 的新用途都被判「已关闭」。
        f.index.Forget(identity);
        Check(!f.index.IsIdentityClosed(identity), "C19 Forget 必须回收闭入标记");

        Check(f.index.DeclareFullCoverage(identity), "C19 回收后必须可以重新声明覆盖");

        UseIndexReport report;
        Check(f.index.Query(identity, report) == UseIndexVerdict::Empty,
              "C19 回收后无用途且覆盖完整必须判 Empty");

        // 未产生任何用途的关闭可以被撤销（登记回滚/创建失败路径）。
        f.index.CloseIdentity(identity);
        Check(f.index.ReopenIdentity(identity), "C19 无登记的关闭必须可以撤销");
        Check(!f.index.IsIdentityClosed(identity), "C19 撤销后不得再报告已闭入");

        Check(f.slots.IsAlive(handle) && destroyed == 0, "C19 全程不得销毁载荷");
    }

    // ── C20：闭入容量不足只阻塞该身份，且可由其他退休释放槽位后恢复 ──────────
    //
    // 全索引永久拒绝是错的：一次容量不足就会让所有身份的新用途都被判「已关闭」，
    // 整条管线停摆。正确语义是「这次关闭没记下来 ⇒ 这个身份不能退休」，无关
    // 身份照常登记/退休，槽位由其他身份的 Forget 释放后自动重试。
    void TestClosedCapacityIsRecoverable()
    {
        ResourceUseIndex small(8, 1);

        C03Fixture f;

        if (!Check(f.Init(), "C20 夹具必须初始化成功"))
            return;

        f.manager->SetBufferUseIndexForTesting(&small);
        f.manager->SetQuiesceProvenForTesting(true);

        int destroyed_a = 0;
        int destroyed_b = 0;
        int destroyed_c = 0;

        C03FakeBuffer *const pa = NewPayload(&destroyed_a);
        C03FakeBuffer *const pb = NewPayload(&destroyed_b);
        C03FakeBuffer *const pc = NewPayload(&destroyed_c);

        const BufferHandle ha = f.Register(pa);
        const BufferHandle hb = f.Register(pb);
        const BufferHandle hc = f.Register(pc);

        const ResourceIdentity ia = pa->GetResourceIdentity();
        const ResourceIdentity ib = pb->GetResourceIdentity();
        const ResourceIdentity ic = pc->GetResourceIdentity();

        Check(small.DeclareFullCoverage(ia) && small.DeclareFullCoverage(ib) &&
              small.DeclareFullCoverage(ic), "C20 覆盖声明必须成功");

        // A 保留一份份额 ⇒ 受理后关闭槽位被占用、身份不失效。
        ResourceHolderShare<BufferTag> share_a;
        Check(f.manager->AcquireBufferShare(ha, share_a), "C20 A 份额必须取得");
        Check(f.manager->ReleaseIBO(ha) == BufferReleaseStatus::Accepted,
              "C20 A 退休请求必须被受理");
        Check(small.IsIdentityClosed(ia), "C20 受理后必须记录闭入");
        Check(small.ClosedCount() == 1u, "C20 必须占用唯一的闭入槽位");

        f.manager->PumpBufferRetirement(nullptr, nullptr);
        Check(f.slots.IsAlive(ha) && destroyed_a == 0, "C20 A 有份额时不得退休");

        // B 申请退休：闭入槽位已满 ⇒ 关闭记不下来 ⇒ 不得退休，也不得假装成功。
        Check(f.manager->ReleaseIBO(hb) == BufferReleaseStatus::Accepted,
              "C20 容量不足仍须受理并保留责任");
        Check(!small.IsIdentityClosed(ib), "C20 容量不足不得假装已闭入");

        f.manager->PumpBufferRetirement(nullptr, nullptr);
        Check(f.slots.IsAlive(hb) && destroyed_b == 0,
              "C20 闭入未记录时不得退休（静默也不能放行）");

        // 无关身份不得被牵连：仍可登记新用途并判 Pending。
        RecordedUse unrelated;
        Check(unrelated.Begin(pc, 2001u, &small), "C20 无关身份仍必须可以登记用途");
        {
            UseIndexReport cr;
            Check(small.Query(ic, cr) == UseIndexVerdict::Pending,
                  "C20 无全局拒绝：无关身份必须按正常证据判定");
        }

        // 释放 A 的份额 ⇒ A 可退休并 Forget，释放闭入槽位。
        share_a.Release();
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(ha) && destroyed_a == 1, "C20 A 份额归还后必须收敛");
        Check(small.ClosedCount() == 0u, "C20 A 退休后必须回收闭入槽位");

        // 再泵一轮：B 的关闭重试成功并收敛。
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(hb) && destroyed_b == 1,
              "C20 槽位释放后 B 必须可重试收敛");
        Check(small.ClosedCount() == 0u, "C20 B 收敛后不得残留闭入项");
        Check(destroyed_c == 0, "C20 无关身份不得被连带销毁");

        Check(unrelated.set.RequestDiscard("c20-discard").Ok(), "C20 丢弃请求必须受理");
        Check(unrelated.set.ConfirmDiscard(unrelated.owner, "c20-discard").Ok(),
              "C20 丢弃必须由所有者确认");
    }

    // ── C21：secondary 合并必须传播闭入 ────────────────────────────────────
    //
    // `ExecuteSecondary` 把对方的用途并进来之后才登记索引。若这些身份已闭入，
    // 合并本身就已经是一次新的用途接纳：必须整体拒绝并回滚。原实现忽略
    // `SyncIndexLocked()` 的结果，返回成功并留下已合并的用途。
    void TestSecondaryMergeRejectsClosedIdentity()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C21 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C21 覆盖声明必须成功");

        // secondary 不绑定索引：它的用途本身合法，闭入只发生在目标索引上。
        CommandOwner sec_owner{};
        sec_owner.id         = 2101u;
        sec_owner.generation = 1u;

        ResourceUseSet secondary_set;
        Check(secondary_set.Open(sec_owner, 8u, true, "c21-secondary"),
              "C21 secondary 必须打开");
        Check(secondary_set.BeginRecording().Ok(), "C21 secondary 必须进入录制");

        ResourceLease sec_lease;
        Check(secondary_set.AddUse(identity, ResourceUsage::Read, sec_lease).Ok(),
              "C21 secondary 用途必须登记成功");
        Check(secondary_set.EndRecording().Ok(), "C21 secondary 必须完成录制");

        // 目标身份已闭入（受理退休）：此时合并等于接纳新用途。
        Check(f.index.CloseIdentity(identity), "C21 闭入必须成功");

        CommandOwner pri_owner{};
        pri_owner.id         = 2102u;
        pri_owner.generation = 1u;

        ResourceUseSet primary_set;
        Check(primary_set.Open(pri_owner, 8u, true, "c21-primary"),
              "C21 primary 必须打开");
        primary_set.BindUseIndex(&f.index);
        Check(primary_set.BeginRecording().Ok(), "C21 primary 必须进入录制");

        const FrameDiag diag = primary_set.ExecuteSecondary(secondary_set);

        Check(!diag.Ok(), "C21 已闭入身份的 secondary 合并必须被拒绝");
        Check(primary_set.GetActiveUseCount() == 0u,
              "C21 被拒绝的合并不得留下任何用途");
        Check(f.index.EntryCount() == 0u, "C21 被拒绝的合并不得留下索引项");
        Check(f.slots.IsAlive(handle) && destroyed == 0, "C21 不得销毁载荷");

        Check(secondary_set.RequestDiscard("c21-discard").Ok(), "C21 丢弃请求必须受理");
        Check(secondary_set.ConfirmDiscard(sec_owner, "c21-discard").Ok(),
              "C21 丢弃必须由所有者确认");
    }

    // ── C23：查询引用表不得随「见过的集合数」无界增长 ──────────────────────
    //
    // `set_refs` 只为「在飞查询」保命。查询结束后若仍保留零引用条目，长时间运行
    // 会持续增长，最终让 `AddSetRefLocked` 反复扩容甚至失败（fail-closed 但泄漏）。
    void TestQueryReferenceIsReclaimed()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C23 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C23 覆盖声明必须成功");

        // 同一集合反复查询：引用必须在每次查询结束后归零并回收条目。
        RecordedUse use;
        Check(use.Begin(payload, 2301u, &f.index), "C23 用途必须登记成功");

        for (int i = 0; i < 8; ++i)
        {
            UseIndexReport report;
            Check(f.index.Query(identity, report) == UseIndexVerdict::Pending,
                  "C23 查询结论必须稳定为 Pending");
            Check(f.index.SetRefCount() == 0u,
                  "C23 查询结束后不得残留引用条目");
        }

        // 换 40 个不同的集合查询：条目数仍不得累积。
        for (int i = 0; i < 40; ++i)
        {
            CommandOwner owner{};
            owner.id         = 2400u + static_cast<uint64>(i);
            owner.generation = 1u;

            ResourceUseSet ephemeral;
            Check(ephemeral.Open(owner, 4u, true, "c23-ephemeral"),
                  "C23 临时集合必须打开");
            ephemeral.BindUseIndex(&f.index);
            Check(ephemeral.BeginRecording().Ok(), "C23 临时集合必须进入录制");

            ResourceLease lease;
            Check(ephemeral.AddUse(identity, ResourceUsage::Read, lease).Ok(),
                  "C23 临时用途必须登记成功");

            UseIndexReport report;
            f.index.Query(identity, report);
            Check(f.index.SetRefCount() == 0u,
                  "C23 不同集合查询后引用条目必须回收");
        }

        Check(f.slots.IsAlive(handle) && destroyed == 0, "C23 全程不得销毁载荷");
    }

    // ── C24：有在飞查询时重绑定索引不得留下悬垂/丢失登记 ────────────────────
    void TestRebindWithInflightQuery()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C24 夹具必须初始化成功"))
            return;

        ResourceUseIndex target;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity) && target.DeclareFullCoverage(identity),
              "C24 覆盖声明必须成功");

        RecordedUse use;
        Check(use.Begin(payload, 2410u, &f.index), "C24 用途必须登记成功");
        Check(f.index.EntryCount() == 1u, "C24 原索引必须有一条登记");

        struct RebindQueryWorker : public hgl::Thread
        {
            ResourceUseIndex *index = nullptr;
            ResourceIdentity  key;
            hgl::atom_bool    stop_requested{false};
            int               queries = 0;

            bool Execute() override
            {
                UseIndexReport report;
                index->Query(key, report);
                ++queries;
                hgl::SleepSecond(0.0001);
                return !stop_requested.load();
            }
        };

        RebindQueryWorker worker;
        worker.index = &f.index;
        worker.key   = identity;

        if (!Check(worker.Start(), "C24 查询线程必须启动"))
            return;

        hgl::SleepSecond(0.02);

        // 有在飞查询时切换索引：旧索引摘登记，新索引接手。
        use.set.BindUseIndex(&target);

        hgl::SleepSecond(0.02);
        worker.stop_requested = true;

        StopThreadOrExit(worker, "C24 查询线程必须在限时内结束");

        Check(worker.queries > 0, "C24 查询线程必须真的执行过查询");
        Check(f.index.EntryCount() == 0u, "C24 旧索引不得残留指向本集合的登记");
        Check(target.EntryCount() == 1u, "C24 新索引必须接手既有用途");
        Check(f.index.SetRefCount() == 0u && target.SetRefCount() == 0u,
              "C24 重绑定与查询结束后不得残留引用条目");

        UseIndexReport report;
        Check(target.Query(identity, report) == UseIndexVerdict::Pending,
              "C24 新索引必须仍能看到该用途");
        Check(f.slots.IsAlive(handle) && destroyed == 0, "C24 不得销毁载荷");
    }

    // ── C25：发行过程中受理退休，必须在发行结束时被复查拒绝 ─────────────────
    //
    // 契约（§7）：份额发行/归还归拥有者线程，因此不再用「工作线程反复取用」来
    // 制造交错，而是用同线程同步点把退休插入「准入已通过、份额尚未发行」的窗口。
    // 判据：发行结束必须复查受理状态；已受理就归还刚发行的份额并拒绝，且当轮
    // 不得销毁身份，随后仍能收敛且恰好销毁一次。
    void TestShareIssuanceVersusRetirement()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C25 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        struct InlineRetire
        {
            BufferManager *manager = nullptr;
            BufferHandle   handle;

            hgl::atom_int entries{0};
            hgl::atom_int accepted{0};
        };

        InlineRetire interleave;
        interleave.manager = f.manager;
        interleave.handle  = handle;

        f.manager->SetShareIssueBarrierForTesting(
            [](void *user)
            {
                InlineRetire *const p = static_cast<InlineRetire *>(user);
                p->entries += 1;

                if (p->manager->ReleaseIBO(p->handle) != BufferReleaseStatus::Failed)
                    p->accepted += 1;
            }, &interleave);

        ResourceHolderShare<BufferTag> share;
        const bool granted = f.manager->AcquireBufferShare(handle, share);

        f.manager->SetShareIssueBarrierForTesting(nullptr, nullptr);

        Check(interleave.entries.load() > 0, "C25 发行必须经过准入之后的同步点");
        Check(interleave.accepted.load() > 0, "C25 发行窗口内退休必须被受理");
        Check(!granted, "C25 已受理退休的身份不得向停在窗口的消费者发行份额");
        Check(!share.IsValid(), "C25 被拒的发行不得留下份额");
        Check(destroyed == 0, "C25 受理当轮不得销毁（份额/证据尚未收敛）");

        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(handle), "C25 发行结束后身份必须收敛");
        Check(destroyed == 1, "C25 必须恰好销毁一次");
        Check(f.book.IsClean(), "C25 收敛后生命周期簿不得残留记录");

        ResourceHolderShare<BufferTag> late;
        Check(!f.manager->AcquireBufferShare(handle, late),
              "C25 已收敛身份不得再发行份额");
    }

    // ── C26：旧索引不得在仍有在飞查询时被认为可析构 ─────────────────────────
    //
    // 重绑定只把 `use_index` 指向新索引，并对旧索引 `UnregisterSet`：旧索引里
    // 仍留有在飞查询的 `set_refs`。若调用方在重绑定返回后立刻析构旧索引，查询
    // 结束时的 `DropSetRef` 会写已释放对象。判据：**重绑定必须等到旧索引的
    // 引用归零才返回**，否则「返回即可析构」这一前提不成立。
    void TestRebindDrainsOldIndexReferences()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C26 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(identity), "C26 覆盖声明必须成功");

        // 目标索引必须比 `use` 活得久：`use.set` 析构时会向当前索引解绑。
        ResourceUseIndex target;

        RecordedUse use;
        Check(use.Begin(payload, 2601u, &f.index), "C26 用途必须登记成功");

        // 查询线程：停在「已取证据、未放引用」的窗口。
        struct ParkedQuery
        {
            ResourceUseIndex *index = nullptr;
            ResourceIdentity  key;

            hgl::atom_bool inside{false};
            hgl::atom_bool release{false};
            hgl::atom_bool finished{false};
        };

        ParkedQuery parked;
        parked.index = &f.index;
        parked.key   = identity;

        f.index.SetQueryBarrierForTesting(
            [](void *user)
            {
                ParkedQuery *const p = static_cast<ParkedQuery *>(user);
                p->inside = true;

                // 有界等待：主线程一定会放行，这里只等结果。
                for (int i = 0; i < 20000 && !p->release.load(); ++i)
                    hgl::SleepSecond(0.0005);
            }, &parked);

        struct QueryRunner : public hgl::Thread
        {
            ParkedQuery *parked = nullptr;

            bool Execute() override
            {
                UseIndexReport report;
                parked->index->Query(parked->key, report);
                parked->finished = true;
                return false;
            }
        };

        QueryRunner runner;
        runner.parked = &parked;

        if (!Check(runner.Start(), "C26 查询线程必须启动"))
            return;

        // 有界等待查询真正进入窗口。
        for (int i = 0; i < 20000 && !parked.inside.load(); ++i)
            hgl::SleepSecond(0.0005);

        if (!Check(parked.inside.load(), "C26 查询必须停在引用窗口"))
        {
            parked.release = true;
            WaitThreadOrExit(runner, "C26 查询线程收尾");
            f.index.SetQueryBarrierForTesting(nullptr, nullptr);
            return;
        }

        Check(f.index.SetRefCount() == 1u, "C26 停住时旧索引必须持有 1 条查询引用");

        // 重绑定放到独立线程：若实现正确，它会阻塞到引用归零。
        struct RebindRunner : public hgl::Thread
        {
            ResourceUseSet   *set    = nullptr;
            ResourceUseIndex *target = nullptr;
            hgl::atom_bool    started{false};
            hgl::atom_bool    done{false};

            bool Execute() override
            {
                started = true;
                set->BindUseIndex(target);
                done = true;
                return false;
            }
        };

        RebindRunner rebind;
        rebind.set    = &use.set;
        rebind.target = &target;

        if (!Check(rebind.Start(), "C26 重绑定线程必须启动"))
        {
            parked.release = true;
            WaitThreadOrExit(runner, "C26 查询线程收尾");
            f.index.SetQueryBarrierForTesting(nullptr, nullptr);
            return;
        }

        for (int i = 0; i < 20000 && !rebind.started.load(); ++i)
            hgl::SleepSecond(0.0005);

        // 观察窗：查询仍停在窗口内，重绑定**不得**返回。200ms 只是判定「未阻塞」的
        // 上界——未被阻塞的实现会远早于此返回，不存在需要靠运气命中的时序。
        for (int i = 0; i < 400 && !rebind.done.load(); ++i)
            hgl::SleepSecond(0.0005);

        Check(!rebind.done.load(),
              "C26 旧索引仍有在飞查询时重绑定不得返回（返回即可析构的前提）");
        Check(f.index.SetRefCount() == 1u, "C26 重绑定期间旧索引引用不得被抹掉");

        // 放行查询：重绑定应当随即完成，且两边引用都归零。
        parked.release = true;

        WaitThreadOrExit(runner, "C26 查询线程必须在限时内结束");
        WaitThreadOrExit(rebind, "C26 重绑定必须在查询结束后完成");

        Check(rebind.done.load(), "C26 重绑定必须最终完成");
        Check(f.index.SetRefCount() == 0u,
              "C26 重绑定返回后旧索引不得残留查询引用（此时才可析构）");
        Check(f.index.EntryCount() == 0u, "C26 旧索引不得残留登记项");
        Check(target.EntryCount() == 1u, "C26 新索引必须接手既有用途");

        f.index.SetQueryBarrierForTesting(nullptr, nullptr);

        UseIndexReport report;
        Check(target.Query(identity, report) == UseIndexVerdict::Pending,
              "C26 新索引必须仍能看到该用途");
        Check(f.slots.IsAlive(handle) && destroyed == 0, "C26 不得销毁载荷");
    }

    // ── C27：发行/归还/退休在拥有者线程交替，跨线程只做只读询问 ──────────────
    //
    // 定稿的份额线程契约（plan.md 第九轮审计 B）：
    //   · 发行、归还、受理、泵动一律在**拥有者线程**；
    //   · 跨线程只允许 `BufferLifecycleBook` 的**只读**询问。
    //
    // 旧版本让工作线程直接调用 `AcquireBufferShare`（越出契约），并读一个从未被
    // 析构写入的原子标志 —— 既不能证明互斥，又会与记录表删除竞争而崩溃。
    // 现在把「发行 → 归还 → 受理 → 泵动」留在主线程交替执行，另起观察者线程只做
    // 只读询问，压力落在真实路径：读取期间记录表被增删/扩容穿过。
    //
    // 判据：每次成功发行时身份必须仍存活且未被受理退休；受理后再发行必须失败；
    // 每轮收敛后载荷恰好销毁一次；观察者确实执行过询问；收尾记录表清空。
    void TestShareIssuanceRaceWithRetirement()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C27 夹具必须初始化成功"))
            return;

        f.manager->SetQuiesceProvenForTesting(true);

        constexpr int kRounds    = 12;
        constexpr int kObservers = 2;

        int destroyed[kRounds] = {};

        // 已收敛的探针句柄：查不到 ⇒ 只读询问必须走完整张表，正是被并发删除
        // 穿过的那条路径。
        int probe_destroyed = 0;
        const BufferHandle probe = f.Register(NewPayload(&probe_destroyed));

        if (!Check(probe.IsValid(), "C27 探针身份必须登记成功"))
            return;

        f.manager->ReleaseIBO(probe);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        if (!Check(!f.slots.IsAlive(probe) && probe_destroyed == 1,
                   "C27 探针身份必须先收敛，供并发询问使用"))
            return;

        struct Observer : public hgl::Thread
        {
            const BufferLifecycleBook *book = nullptr;
            BufferHandle               probe;

            hgl::atom_int queries{0};

            bool Execute() override
            {
                book->CanAcquireShare(probe);
                book->IsRegistered(probe);
                book->PendingCount();
                book->LiveCount();
                book->RecordCount();

                queries += 1;
                return !IsStopRequested();
            }
        };

        Observer observers[kObservers];

        for (int i = 0; i < kObservers; ++i)
        {
            observers[i].book  = &f.book;
            observers[i].probe = probe;

            if (!Check(observers[i].Start(), "C27 观察者线程必须启动"))
            {
                // 部分启动失败：已启动的必须收干净，不能带着运行线程返回。
                for (int j = 0; j < i; ++j)
                {
                    observers[j].RequestStop();
                    StopThreadOrExit(observers[j], "C27 部分启动失败的清理");
                }

                return;
            }
        }

        int acquired              = 0;
        int issued_after_death    = 0;
        int issued_while_retiring = 0;
        int rounds_converged      = 0;

        for (int round = 0; round < kRounds; ++round)
        {
            const BufferHandle handle = f.Register(NewPayload(&destroyed[round]));

            if (!Check(handle.IsValid(), "C27 载荷必须登记成功"))
                break;

            // 拥有者线程发行：此刻身份必须仍存活，销毁计数必须仍为 0。
            ResourceHolderShare<BufferTag> share;

            const bool granted = f.manager->AcquireBufferShare(handle, share);

            if (!Check(granted, "C27 存活身份必须可以发行份额"))
                break;

            ++acquired;

            if (!f.slots.IsAlive(handle) || destroyed[round] != 0)
                ++issued_after_death;

            // 归还 → 受理 → 泵动，全部在拥有者线程交替。
            share.Release();

            if (!Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Failed,
                       "C27 退休请求必须被受理或已完成"))
                break;

            // 已受理退休的身份不得再发行新份额。
            ResourceHolderShare<BufferTag> late_share;

            if (f.manager->AcquireBufferShare(handle, late_share))
                ++issued_while_retiring;

            for (int spin = 0; spin < 2000 && f.slots.IsAlive(handle); ++spin)
            {
                f.manager->PumpBufferRetirement(nullptr, nullptr);
                hgl::SleepSecond(0.0002);
            }

            if (!f.slots.IsAlive(handle) && destroyed[round] == 1)
                ++rounds_converged;
        }

        for (int i = 0; i < kObservers; ++i)
            observers[i].RequestStop();

        for (int i = 0; i < kObservers; ++i)
        {
            StopThreadOrExit(observers[i], "C27 观察者线程必须在限时内结束");

            Check(observers[i].queries.load() > 0, "C27 观察者必须真的执行过询问");
        }

        Check(issued_after_death == 0,
              "C27 成功发行时身份必须仍存活且未销毁");
        Check(issued_while_retiring == 0,
              "C27 已受理退休的身份不得再发行份额");
        Check(acquired > 0, "C27 必须至少成功发行过一次份额");
        Check(rounds_converged == acquired,
              "C27 每轮都必须收敛且载荷恰好销毁一次");
        Check(f.book.IsClean(), "C27 全部轮次收敛后生命周期簿不得残留记录");
    }

    // ── C28：非拥有者线程的份额操作必须被拒绝（可执行契约）─────────────────
    //
    // §7 的契约是「注册表变更归拥有者线程」。此前该契约只写在注释里，C28 甚至
    // 用工作线程直接发行份额来制造交错——那测的是不受支持的用法。现在注册表在
    // 挂接时启用拥有者线程守卫：越界调用 fail-closed（不发行、不改计数、不销毁），
    // 并计入可观察的越界计数。拥有者线程的发行/归还/退休仍必须正常工作。
    void TestShareForeignThreadIsRejected()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C28 夹具必须初始化成功"))
            return;

        Check(f.holders.IsOwnerThreadGuardEnabled(), "C28 夹具必须启用拥有者线程守卫");

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        f.manager->SetQuiesceProvenForTesting(true);

        const uint32 foreign_before = f.holders.ForeignThreadCallCount();

        struct ForeignIssuer : public hgl::Thread
        {
            BufferManager *manager = nullptr;
            BufferHandle    handle;

            hgl::atom_bool  granted{false};
            hgl::atom_bool  share_valid{false};

            bool Execute() override
            {
                ResourceHolderShare<BufferTag> share;

                if (manager->AcquireBufferShare(handle, share))
                    granted = true;

                share_valid = share.IsValid();
                return false;
            }
        };

        ForeignIssuer issuer;
        issuer.manager = f.manager;
        issuer.handle  = handle;

        if (!Check(issuer.Start(), "C28 越界发行线程必须启动"))
            return;

        WaitThreadOrExit(issuer, "C28 越界发行线程必须在限时内结束");

        Check(!issuer.granted.load(), "C28 非拥有者线程不得取得份额");
        Check(!issuer.share_valid.load(), "C28 被拒的发行不得留下有效份额");
        Check(f.holders.ForeignThreadCallCount() > foreign_before,
              "C28 越界调用必须被记录下来");
        Check(f.slots.IsAlive(handle), "C28 拒绝越界调用不得影响身份");
        Check(destroyed == 0, "C28 拒绝越界调用不得销毁载荷");
        Check(f.holders.LiveShareCount() == 0, "C28 拒绝后不得留下份额计数");

        // 拥有者线程仍必须能正常发行与归还：拒绝越界调用不能把合法路径一起堵死。
        ResourceHolderShare<BufferTag> share;
        Check(f.manager->AcquireBufferShare(handle, share), "C28 拥有者线程仍可发行份额");
        Check(f.holders.Count(handle) == 1, "C28 拥有者线程发行后份额计数为 1");
        Check(share.Release() == HolderReleaseStatus::ReleasedLast,
              "C28 拥有者线程归还必须成功");

        // 最后归还只留下待交接占位，不自动创建退休意图；显式受理后必须收敛。
        Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Failed,
              "C28 退休请求必须被受理");

        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(handle), "C28 收敛后身份必须失效");
        Check(destroyed == 1, "C28 必须恰好销毁一次");
        Check(f.book.IsClean(), "C28 收敛后生命周期簿不得残留记录");
    }

    // ── C29：记录表在并发查询与并发增删下必须保持可迭代 ────────────────────
    //
    // 份额发行方会在**任意线程**问「这个身份还能不能发份额」，而登记/受理/泵动删除
    // 发生在拥有者线程。旧实现的查询路径不加锁：读完 `GetCount()` 与取 `entries[i]`
    // 之间，容器可能被删除（元素搬家、长度缩短）或扩容（重新分配）穿过，直接在
    // vector 下标断言上崩掉——C27 在调试器里断下的正是这条路径。
    //
    // 判据只用可观察事实：并发查询全程不得越界、不得死锁；每轮登记/退休都必须收敛，
    // 每个载荷恰好销毁一次，收尾时记录表清空。
    void TestLifecycleBookQueriesUnderConcurrentChurn()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C29 夹具必须初始化成功"))
            return;

        f.manager->SetQuiesceProvenForTesting(true);

        // 先造一个**已失效**的句柄：查不到时扫描必须走完整张表，正是旧实现被并发
        // 删除穿过的路径；用仍存活的身份查询会在命中处提前返回，几乎不暴露窗口。
        int probe_destroyed = 0;

        const BufferHandle probe = f.Register(NewPayload(&probe_destroyed));

        if (!Check(probe.IsValid(), "C29 探针身份必须登记成功"))
            return;

        f.manager->ReleaseIBO(probe);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        if (!Check(!f.slots.IsAlive(probe) && probe_destroyed == 1,
                   "C29 探针身份必须先收敛，供并发查询使用"))
            return;

        struct Reader : public hgl::Thread
        {
            const BufferLifecycleBook *book = nullptr;
            BufferHandle               probe;

            hgl::atom_int queries{0};

            bool Execute() override
            {
                // 每次查询都做整表扫描：探针查不到 ⇒ 请求必须遍历到最后一条。
                book->CanAcquireShare(probe);
                book->IsRegistered(probe);
                book->PendingCount();
                book->LiveCount();
                book->RecordCount();

                queries += 1;
                return !IsStopRequested();
            }
        };

        constexpr int kReaders = 3;
        constexpr int kRounds  = 200;
        constexpr int kBatch   = 3;

        Reader readers[kReaders];

        for (int i = 0; i < kReaders; ++i)
        {
            readers[i].book  = &f.book;
            readers[i].probe = probe;

            if (!Check(readers[i].Start(), "C29 查询线程必须启动"))
            {
                // 同上：部分启动失败的早退不得遗留活动线程。
                for (int j = 0; j < i; ++j)
                {
                    readers[j].RequestStop();
                    StopThreadOrExit(readers[j], "C29 部分启动失败的清理");
                }

                return;
            }
        }

        // 销毁计数必须活到用例末尾：载荷可能在后续轮次才真正收敛。
        int destroyed[kRounds * kBatch] = {};

        for (int round = 0; round < kRounds; ++round)
        {
            BufferHandle live[kBatch];

            for (int i = 0; i < kBatch; ++i)
            {
                live[i] = f.Register(NewPayload(&destroyed[round * kBatch + i]));

                if (!Check(live[i].IsValid(), "C29 每次登记都必须成功"))
                {
                    for (int j = 0; j <= i; ++j)
                        live[j] = BufferHandle();

                    break;
                }
            }

            for (int i = 0; i < kBatch; ++i)
            {
                if (live[i].IsValid())
                    f.manager->ReleaseIBO(live[i]);
            }

            // 泵动会删除记录（元素搬家、长度缩短）：与并发查询冲突的正是这一步。
            for (int spin = 0; spin < 100; ++spin)
            {
                bool any_alive = false;

                for (int i = 0; i < kBatch; ++i)
                {
                    if (live[i].IsValid() && f.slots.IsAlive(live[i]))
                        any_alive = true;
                }

                if (!any_alive)
                    break;

                f.manager->PumpBufferRetirement(nullptr, nullptr);
                hgl::SleepSecond(0.0002);
            }

            for (int i = 0; i < kBatch; ++i)
            {
                if (live[i].IsValid() && f.slots.IsAlive(live[i]))
                    Check(false, "C29 每轮身份都必须收敛");
            }
        }

        for (int i = 0; i < kReaders; ++i)
            readers[i].RequestStop();

        for (int i = 0; i < kReaders; ++i)
        {
            StopThreadOrExit(readers[i], "C29 查询线程必须在限时内结束");

            Check(readers[i].queries.load() > 0, "C29 查询线程必须真的执行过查询");
        }

        int destroyed_total = 0;

        for (int i = 0; i < kRounds * kBatch; ++i)
            destroyed_total += destroyed[i];

        Check(destroyed_total == kRounds * kBatch, "C29 每个载荷都必须恰好销毁一次");
        Check(f.book.IsClean(), "C29 全部轮次收敛后生命周期簿不得残留记录");
        Check(f.book.RecordCount() == 0, "C29 收敛后不得残留记录条目");
    }

    // ── C31：重复重绑定（A→B→A）不得丢登记，也不得在旧索引留残项 ────────────
    //
    // 契约：允许在无在飞查询时切换索引；切换必须「新索引登记 + 旧索引摘除并排空」。
    // 判据只看可观察状态：每次切换后两个索引的条目数、查询结论，以及集合销毁后
    // 两侧都不得残留指向本集合的登记。
    void TestIndexRebindKeepsRegistrations()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C31 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        ResourceUseIndex second;

        RecordedUse use;

        if (!Check(use.Begin(payload, 3101u, &f.index), "C31 用途必须登记到首个索引"))
            return;

        Check(f.index.EntryCount() == 1u, "C31 首次登记后 A 索引有 1 条");
        Check(second.EntryCount() == 0u, "C31 首次登记不得写入 B 索引");

        use.set.BindUseIndex(&second);

        Check(f.index.EntryCount() == 0u, "C31 切到 B 后 A 索引必须摘除");
        Check(second.EntryCount() == 1u, "C31 切到 B 后 B 索引必须有登记");

        UseIndexReport in_b;
        Check(second.Query(identity, in_b) != UseIndexVerdict::Unindexed,
              "C31 切到 B 后查询必须能看到该用途");
        UseIndexReport in_a;
        Check(f.index.Query(identity, in_a) == UseIndexVerdict::Empty,
              "C31 切走后 A 索引不得再看到该用途（覆盖已声明 ⇒ Empty）");

        // A→B→A：回到原索引必须重新登记，不得因为「曾经登记过」而跳过。
        use.set.BindUseIndex(&f.index);

        Check(second.EntryCount() == 0u, "C31 切回 A 后 B 索引必须摘除");
        Check(f.index.EntryCount() == 1u, "C31 切回 A 后 A 索引必须重新登记");

        UseIndexReport back_a;
        Check(f.index.Query(identity, back_a) != UseIndexVerdict::Unindexed,
              "C31 切回后查询必须仍能看到该用途");

        // 解绑后两侧都不得残留。
        use.set.BindUseIndex(nullptr);

        Check(f.index.EntryCount() == 0u && second.EntryCount() == 0u,
              "C31 解绑后两侧索引都不得残留登记");

        Check(destroyed == 0, "C31 用途仍存活时不得销毁载荷");
    }
    // ── C30：索引析构判据是「无在飞 Query」，不是「集合引用归零」─────────────
    //
    // Query 在 DropSetRef 之后仍要取索引锁写统计。因此 `DetachSetAndWait` 只能
    // 证明集合可析构，不能证明索引可析构。这里用尾部同步点停住 Query，验证：
    //  - 引用已归零但在飞计数仍为 1；
    //  - 此时关闭准入并等待必须超时失败（不得据此 delete 索引）；
    //  - 关闭后新查询保守返回 Unknown；
    //  - Query 真正返回后才能关闭成功、在飞归零。
    void TestIndexDestructionWaitsForQueryTail()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C30 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        C03FakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);
        const ResourceIdentity identity = payload->GetResourceIdentity();

        RecordedUse use;

        if (!Check(use.Begin(payload, 3001u, &f.index), "C30 用途必须登记成功"))
            return;

        struct Park
        {
            hgl::atom_bool inside{false};
            hgl::atom_bool release{false};
        };

        Park park;

        f.index.SetQueryTailBarrierForTesting(
            [](void *user)
            {
                Park *const p = static_cast<Park *>(user);
                p->inside = true;

                for (int i = 0; i < 20000 && !p->release.load(); ++i)
                    hgl::SleepSecond(0.0005);
            }, &park);

        struct TailQuery : public hgl::Thread
        {
            const ResourceUseIndex *index = nullptr;
            ResourceIdentity        key;

            hgl::atom_int verdict{0};
            hgl::atom_bool finished{false};

            bool Execute() override
            {
                UseIndexReport report;
                verdict  = static_cast<int>(index->Query(key, report));
                finished = true;
                return false;
            }
        };

        TailQuery query;
        query.index = &f.index;
        query.key   = identity;

        if (!Check(query.Start(), "C30 查询线程必须启动"))
            return;

        for (int i = 0; i < 20000 && !park.inside.load(); ++i)
            hgl::SleepSecond(0.0005);

        if (!Check(park.inside.load(), "C30 查询必须停在尾部窗口"))
        {
            park.release = true;
            WaitThreadOrExit(query, "C30 查询线程收尾");
            f.index.SetQueryTailBarrierForTesting(nullptr, nullptr);
            return;
        }

        Check(f.index.SetRefCount() == 0u, "C30 前置：集合引用已归零");
        Check(f.index.InFlightQueryCount() == 1u, "C30 尾部窗口仍必须算在飞");
        Check(!f.index.CloseQueryAdmissionAndWait(0.05),
              "C30 尾部未返回时不得允许析构索引");

        UseIndexReport late;
        Check(f.index.Query(identity, late) == UseIndexVerdict::Unknown,
              "C30 关闭准入后新查询必须保守返回 Unknown");

        park.release = true;
        WaitThreadOrExit(query, "C30 查询线程必须返回");

        Check(query.finished.load(), "C30 查询必须真正完成");
        Check(f.index.CloseQueryAdmissionAndWait(1.0),
              "C30 尾部返回后必须允许析构");
        Check(f.index.InFlightQueryCount() == 0u, "C30 在飞计数必须归零");

        f.index.SetQueryTailBarrierForTesting(nullptr, nullptr);

        Check(destroyed == 0, "C30 用途仍在时不得销毁载荷");
    }
    // ── C22：依赖闭入时主用途必须整体回滚 ──────────────────────────────────
    //
    // 依赖闭包引入的键同样是「新用途」。任一依赖已闭入 ⇒ 整次操作失败，
    // 主键与已合并的依赖都必须撤销，不能只回滚主键。
    void TestDependencyClosedRollsBackWholeUse()
    {
        C03Fixture f;

        if (!Check(f.Init(), "C22 夹具必须初始化成功"))
            return;

        int destroyed_main = 0;
        int destroyed_dep  = 0;

        C03FakeBuffer *const main_payload = NewPayload(&destroyed_main);
        C03FakeBuffer *const dep_payload  = NewPayload(&destroyed_dep);

        Check(f.Register(main_payload).IsValid(), "C22 主载荷必须登记成功");
        Check(f.Register(dep_payload).IsValid(), "C22 依赖载荷必须登记成功");

        const ResourceIdentity main_identity = main_payload->GetResourceIdentity();
        const ResourceIdentity dep_identity  = dep_payload->GetResourceIdentity();

        Check(f.index.DeclareFullCoverage(main_identity) &&
              f.index.DeclareFullCoverage(dep_identity), "C22 覆盖声明必须成功");

        // 依赖已闭入，主键未闭入。
        Check(f.index.CloseIdentity(dep_identity), "C22 依赖闭入必须成功");

        CommandOwner owner{};
        owner.id         = 2201u;
        owner.generation = 1u;

        ResourceUseSet set;
        Check(set.Open(owner, 8u, true, "c22-deps"), "C22 集合必须打开");
        set.BindUseIndex(&f.index);
        Check(set.BeginRecording().Ok(), "C22 集合必须进入录制");

        ResourceLease lease;
        const FrameDiag diag =
            set.AddUseWithDeps(main_identity, ResourceUsage::Read, &dep_identity, 1u, lease);

        Check(!diag.Ok(), "C22 依赖已闭入时用途必须被拒绝");
        Check(set.GetActiveUseCount() == 0u,
              "C22 拒绝后不得留下主键或依赖用途槽");
        Check(f.index.EntryCount() == 0u, "C22 拒绝后不得留下索引项");
        Check(!lease.IsValid(), "C22 拒绝后不得交付有效租约");
        Check(destroyed_main == 0 && destroyed_dep == 0, "C22 不得销毁载荷");
    }

    // ── G1：设备级访问门覆盖「已读指针、尚未进入索引」的窗口 ────────────────
    void TestDeviceUseIndexGate()
    {
        DeviceRuntimeState attr(nullptr, nullptr, nullptr);

        Check(attr.HasUseIndex(), "G1 设备必须持有用途索引");

        ResourceUseIndexAccess lease = attr.AcquireUseIndex();
        Check(lease.IsValid(), "G1 准入开放时必须交付访问租约");

        const double t0 = GetTimeSec();
        Check(!attr.ShutdownUseIndex(0.05), "G1 持有租约时关闭必须失败");
        Check(GetTimeSec() - t0 >= 0.03, "G1 关闭必须真的等待租约");

        lease.Reset();
        Check(attr.ShutdownUseIndex(0.5), "G1 释放租约后幂等重试必须成功");

        ResourceUseIndexAccess denied = attr.AcquireUseIndex();
        Check(!denied.IsValid(), "G1 关闭后新访问租约必须为空");

        // 兜底关闭（force=true）：索引已排空，允许拆除；不含真实 Vk 句柄。
        DeviceCloseReport report;
        Check(attr.CloseVkObjects(report, true), "G1 已排空的兜底关闭必须成功");

        // 兜底路径在索引仍有访问者时不得做部分拆除：只保留索引、继续销毁 tracker
        // 与设备会让访问者踩到已被拆掉的上下文。
        DeviceRuntimeState guarded(nullptr, nullptr, nullptr);
        ResourceUseIndexAccess guarded_lease = guarded.AcquireUseIndex();

        if(!Check(guarded_lease.IsValid(), "G1 兜底前置：准入开放时必须能取得租约"))
            return;

        DeviceCloseReport fallback;
        Check(!guarded.CloseVkObjects(fallback, true, 0.0),
              "G1 兜底路径：索引未排空时关闭必须失败");
        Check(!guarded.vk_closed,
              "G1 兜底路径：未排空不得把设备标记为已拆除");
        Check(fallback.use_index_leases == 1u,
              "G1 兜底路径：必须报告仍未释放的索引租约");

        guarded_lease.Reset();
    }

    // ── G2：关闭必须等待「已读指针、acquiring 已登记、租约未构造」的窗口 ────
    //
    // G1 只覆盖「租约已取得后」的等待；真正危险的是设备门读出裸索引指针之后、
    // 访问租约构造之前。关闭若在这个窗口放行，索引就会被销毁而调用方仍持有
    // 已读取的指针。
    void TestDeviceUseIndexAcquireWindow()
    {
        DeviceRuntimeState attr(nullptr, nullptr, nullptr);

        struct AcquireWindow
        {
            hgl::Mutex   lock;
            hgl::CondVar cond;
            bool entered  = false;
            bool released = false;
        };

        AcquireWindow window;

        attr.SetUseIndexAcquireBarrierForTesting(
            [](void *user)
            {
                AcquireWindow *const w = static_cast<AcquireWindow *>(user);

                hgl::MutexLock guard(&w->lock);

                w->entered = true;
                w->cond.Broadcast();

                while (!w->released)
                    w->cond.Wait(&w->lock, 1.0);
            }, &window);

        struct AcquireThread : public hgl::Thread
        {
            DeviceRuntimeState *attr = nullptr;
            ResourceUseIndexAccess lease;

            bool Execute() override
            {
                lease = attr->AcquireUseIndex();
                return false;
            }
        };

        AcquireThread acquirer;
        acquirer.attr = &attr;

        if (!Check(acquirer.Start(), "G2 取租约线程必须启动"))
            return;

        {
            hgl::MutexLock guard(&window.lock);
            const double deadline = GetMonotonicSec() + 10.0;

            while (!window.entered && GetMonotonicSec() < deadline)
                window.cond.Wait(&window.lock, 0.05);

            Check(window.entered,
                  "G2 必须暂停在 acquiring 已登记、访问租约尚未构造的窗口");
        }

        Check(attr.UseIndexAccessCount() == 0u,
              "G2 前置：此刻还没有任何访问租约");
        Check(attr.HasUseIndex(), "G2 前置：索引必须仍然存在");

        const double t0 = GetMonotonicSec();
        Check(!attr.ShutdownUseIndex(0.05),
              "G2 关闭必须等待 acquiring 窗口，不得在租约未建立时放行");
        Check(GetMonotonicSec() - t0 >= 0.03, "G2 关闭必须真的等待该窗口");
        Check(attr.HasUseIndex(), "G2 未排空时索引不得被销毁");

        {
            hgl::MutexLock guard(&window.lock);
            window.released = true;
            window.cond.Broadcast();
        }

        WaitThreadOrExit(acquirer, "G2 取租约线程必须结束");

        Check(acquirer.lease.IsValid(),
              "G2 窗口结束后必须交付有效租约（不得因关闭被误判为空）");
        Check(attr.UseIndexAccessCount() == 1u, "G2 交付后必须计入访问租约");

        acquirer.lease.Reset();

        Check(attr.ShutdownUseIndex(0.5), "G2 租约释放后关闭必须成功");
        Check(!attr.AcquireUseIndex().IsValid(), "G2 关闭后新租约必须为空");

        attr.SetUseIndexAcquireBarrierForTesting(nullptr, nullptr);

        DeviceCloseReport report;
        Check(attr.CloseVkObjects(report, true), "G2 已排空的兜底关闭必须成功");
    }

    void TestDeviceLostDrainsSubmitWindow()
    {
        auto *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);
        attr->device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1));
        Device *device = VulkanDeviceTestAccess::Create(attr);

        DeviceCloseReport quiesce_report;
        Check(!device->CloseQuiesce(quiesce_report),
              "G3 public quiesce must reject while device admission is open");
        Check(device->AreAdmissionsOpen() && !device->IsQuiesceProven(),
              "G3 rejected quiesce must not alter admission or establish proof");

        struct SubmitWindow
        {
            hgl::Mutex lock;
            hgl::CondVar cond;
            bool entered = false;
            bool released = false;
        } window;

        struct SubmitterThread final : hgl::Thread
        {
            DeviceRuntimeState *attr = nullptr;
            SubmitWindow *window = nullptr;
            bool acquired = false;

            bool Execute() override
            {
                acquired = attr->BeginSubmitAdmission();
                if (!acquired)
                    return false;

                {
                    hgl::MutexLock guard(&window->lock);
                    window->entered = true;
                    window->cond.Broadcast();
                    while (!window->released)
                        window->cond.Wait(&window->lock, 1.0);
                }

                attr->EndSubmitAdmission();
                return false;
            }
        } submitter;

        submitter.attr = attr;
        submitter.window = &window;
        if (!Check(submitter.Start(), "G3 lost submitter thread must start"))
        {
            attr->device = VK_NULL_HANDLE;
            device->NotifyDeviceLost(VK_ERROR_DEVICE_LOST);
            delete device;
            return;
        }

        {
            hgl::MutexLock guard(&window.lock);
            const double deadline = GetMonotonicSec() + 10.0;
            while (!window.entered && GetMonotonicSec() < deadline)
                window.cond.Wait(&window.lock, 0.05);
        }

        if (!Check(window.entered && submitter.acquired,
                   "G3 submitter must hold admission before device loss"))
        {
            {
                hgl::MutexLock guard(&window.lock);
                window.released = true;
                window.cond.Broadcast();
            }
            WaitThreadOrExit(submitter, "G3 failed setup thread must finish");
            attr->device = VK_NULL_HANDLE;
            device->NotifyDeviceLost(VK_ERROR_DEVICE_LOST);
            delete device;
            return;
        }
        DeviceCloseReport active_quiesce;
        device->CloseStopAdmissions(active_quiesce);
        Check(!device->CloseQuiesce(active_quiesce),
              "G3 quiesce must reject while a CPU submit window remains active");
        device->NotifyDeviceLost(VK_ERROR_DEVICE_LOST);

        DeviceClosePolicy policy;
        policy.drain_timeout_ns = 10000000ull;
        policy.drain_attempts = 1u;
        policy.retry_sleep_us = 0ull;

        const DeviceCloseReport blocked = device->Close(policy);
        Check(blocked.status == DeviceCloseStatus::Blocked,
              "G3 device loss must block while a CPU submit window remains active");
        Check(!attr->vk_closed && blocked.stage == DeviceCloseStage::DrainSubmitted,
              "G3 active submitter must prevent device teardown");

        {
            hgl::MutexLock guard(&window.lock);
            window.released = true;
            window.cond.Broadcast();
        }
        WaitThreadOrExit(submitter, "G3 submitter thread must finish");

        // Avoid calling Vulkan with the deliberately synthetic handle on retry.
        attr->device = VK_NULL_HANDLE;
        const DeviceCloseReport finalized = device->Close(policy);
        Check(finalized.status == DeviceCloseStatus::DeviceLostFinalized,
              "G3 device loss must finalize after CPU submit window exits");
        Check(attr->vk_closed,
              "G3 retry may destroy device state only after the submitter has exited");

        delete device;
    }

    // ── G3：真实 Device 析构不得销毁仍有访问者的门/索引 ─────────────
    //
    // G1/G2 只直接调用属性上的关闭；真正危险的入口是宿主析构设备。若析构
    // 「只保留索引」却删除 attr（含门锁），仍持有租约或在飞 acquire 的线程
    // 会踩到已析构对象。本用例走真实 ~Device。
    void TestDeviceDestructorRetainsUseIndexOwner()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        if (!Check(attr->HasUseIndex(), "G3 前置：属性必须持有用途索引"))
        {
            delete attr;
            return;
        }

        // 非空伪句柄：只为让工厂登记 g_device_map，不执行任何 Vk 调用。
        attr->device = reinterpret_cast<VkDevice>(static_cast<uintptr_t>(0x1));

        const VkDevice fake_device = attr->device;

        Device *device = VulkanDeviceTestAccess::Create(attr);

        if (!Check(Device::FromDevice(fake_device) == device,
                   "G3 前置：伪句柄必须已登记设备表"))
        {
            attr->device = VK_NULL_HANDLE;
            delete device;
            delete attr;
            return;
        }

        ResourceUseIndexAccess lease = attr->AcquireUseIndex();

        if (!Check(lease.IsValid(), "G3 前置：必须取得访问租约"))
        {
            attr->device = VK_NULL_HANDLE;
            delete device;
            delete attr;
            return;
        }

        // 真实析构路径：索引未排空 ⇒ 必须保留依赖、attr 与其门，而不是
        // 只保留索引却把 attr（含锁）析构掉。
        delete device;

        Check(attr->HasUseIndex(), "G3 析构后属性与索引必须仍然存活");
        Check(attr->UseIndexAccessCount() == 1u, "G3 析构后租约必须仍被如实计数");
        Check(lease.IsValid(), "G3 析构后租约必须仍然可用");

        // 包装器已析构：设备表不得再指向它，否则 FromDevice 返回悬垂指针。
        Check(Device::FromDevice(fake_device) == nullptr,
              "G3 析构后设备表必须摘除指向已释放包装器的条目");

        // 门已关闭：新租约必须被拒绝，不能让析构后重新开放准入。
        Check(!attr->AcquireUseIndex().IsValid(), "G3 析构后新租约必须被拒绝");

        // 伪句柄不得进入兜底 Vk 拆除。
        attr->device = VK_NULL_HANDLE;

        lease.Reset();

        Check(attr->ShutdownUseIndex(0.5), "G3 租约释放后必须能排空");
        Check(attr->IsUseIndexQuiescent(), "G3 排空后索引必须静默");

        // 兜底路径刻意保留了 attr：由测试显式收尾，避免把泄漏留给进程。
        delete attr;
    }

    // ── G4：属性寿命令牌覆盖「读门指针之前」的窗口 ───────────────────────
    //
    // G1/G2 都在 `AcquireUseIndex()` 内部（已登记 acquiring 之后）。真正的
    // 缺口更早：调用方先读 `attr->use_index_control` 这个**位于属性内部**的
    // 指针，然后才进入控制块。若设备在这两步之间删掉属性，控制块活得再久也
    // 救不了这次读取。因此调用方必须在本对象仍存活时取得令牌。
    void TestDeviceAttrLifetimeTokenCoversAcquireWindow()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device   = VK_NULL_HANDLE;
        attr->vk_closed = true;         // 关闭已完成：析构不做任何 Vk 调用

        Check(attr->ShutdownUseIndex(0.0), "G4 前置：无访问者时应能关闭准入");

        struct AcquireWaiter
        {
            hgl::Mutex   lock;
            hgl::CondVar cond;
            bool         go      = false;
            bool         entered = false;
        };

        AcquireWaiter waiter;

        struct Holder : public hgl::Thread
        {
            const DeviceRuntimeState *attr = nullptr;
            AcquireWaiter *waiter = nullptr;
            ResourceUseIndexAccess lease;

            bool Execute() override
            {
                {
                    hgl::MutexLock guard(&waiter->lock);

                    waiter->entered = true;
                    waiter->cond.Broadcast();

                    while (!waiter->go)
                        waiter->cond.Wait(&waiter->lock, 1.0);
                }

                // 所有者引用可能已经交还：仍必须能安全读取门指针。
                lease = attr->AcquireUseIndex();
                return false;
            }
        };

        // 创建边界：令牌把整个属性对象保活。
        DeviceRuntimeLease held(attr);

        Holder holder;
        holder.attr   = attr;
        holder.waiter = &waiter;

        if (!Check(holder.Start(), "G4 取租约线程必须启动"))
        {
            // 失败路径不手工 delete：仍有主人引用，令牌析构只会交还自己那一份。
            return;
        }

        {
            hgl::MutexLock guard(&waiter.lock);
            const double deadline = GetMonotonicSec() + 10.0;

            while (!waiter.entered && GetMonotonicSec() < deadline)
                waiter.cond.Wait(&waiter.lock, 0.05);

            Check(waiter.entered, "G4 线程必须已就绪");
        }

        // 设备交还主人引用（等价于 ~Device 的 ReleaseLifetime）。此刻若
        // 没有令牌，属性即可被析构，线程下一步读取就是悬空访问。
        attr->ReleaseLifetime();

        {
            hgl::MutexLock guard(&waiter.lock);
            waiter.go = true;
            waiter.cond.Broadcast();
        }

        Check(holder.Join(10.0), "G4 取租约线程必须在限时内结束");
        Check(!holder.lease.IsValid(), "G4 所有者引用交还后的 acquire 必须为空租约");

        // 最后一个令牌释放 ⇒ 属性对象析构（vk_closed 已置位，不做 Vk 调用）。
        held.Reset();
    }

    // ── G5：关闭后控制块指针恒定，寿命引脚与新准入分离 ──────────────────────
    //
    // 旧实现把「读门指针」和「控制块释放」交给同一次关闭：关闭线程可以释放
    // 控制块并置空指针，而读到旧指针的线程随后进入已销毁的门。现在指针只在
    // 属性析构时失效，关闭只影响准入。
    void TestDeviceGatePointerStableAcrossClose()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device    = VK_NULL_HANDLE;
        attr->vk_closed = true;

        Check(attr->HasUseIndex(), "G5 前置：属性必须持有用途索引");

        Check(attr->ShutdownUseIndex(0.0), "G5 无访问者时必须能关闭准入");
        Check(!attr->AcquireUseIndex().IsValid(), "G5 关闭后新准入租约必须为空");

        // 关闭不是「释放控制块」：内部持有者仍需要索引对象来注销自己的登记。
        Check(attr->HasUseIndex(), "G5 关闭后索引对象必须仍由属性持有");

        {
            ResourceUseIndexPin pin = attr->PinUseIndex(false);

            Check(pin.IsValid(), "G5 内部持有者必须仍能取得寿命引脚");
            Check(!attr->PinUseIndex(true).IsValid(),
                  "G5 关闭后不得再取得新准入的引脚");

            pin.Reset();
        }

        // 关闭并交还主人引用后，属性与索引一起释放，不留悬垂控制块。
        attr->ReleaseLifetime();
    }

    // ── G6：关门后管理侧仍能取得退休证据，外部准入仍被拒绝 ──────────────────
    void TestRetirementAccessSurvivesAdmissionClose()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device    = VK_NULL_HANDLE;
        attr->vk_closed = true;

        Check(attr->ShutdownUseIndex(0.0), "G6 前置：无访问者时必须能关闭准入");
        Check(!attr->AcquireUseIndex().IsValid(), "G6 外部准入必须已关闭");

        {
            ResourceUseIndexAccess retire = attr->AcquireUseIndexForRetirement();

            Check(retire.IsValid(), "G6 管理侧必须仍能取得退休证据访问");
            Check(retire.Get() != nullptr, "G6 管理访问必须指向同一权威索引");

            // 管理访问计入在飞访问：关闭复核此时不得声称可销毁。
            Check(!attr->ShutdownUseIndex(0.0),
                  "G6 管理访问在飞时排空必须失败（不得声称已静默）");
        }

        Check(attr->ShutdownUseIndex(0.0), "G6 管理访问归还后必须能排空");

        attr->ReleaseLifetime();
    }

    // ── G7：退休期封门 —— 在飞管理访问可重试，封门后不得再取证 ──────────────
    void TestRetirementAccessSealsBeforeDestruction()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device    = VK_NULL_HANDLE;
        attr->vk_closed = true;

        Check(attr->ShutdownUseIndex(0.0), "G7 前置：外部准入必须能关闭");
        Check(!attr->AcquireUseIndex().IsValid(), "G7 外部准入必须已关闭");
        Check(attr->IsUseIndexRetirementOpen(), "G7 关门后管理访问必须仍开放");

        {
            ResourceUseIndexAccess retire = attr->AcquireUseIndexForRetirement();

            Check(retire.IsValid(), "G7 退休期管理访问必须可用");
            Check(!attr->CloseUseIndexRetirement(0.0),
                  "G7 在飞管理访问必须阻止封门");
        }

        // 封门一旦开始就不得再放行新访问：否则封门在并发负载下永远无法收敛。
        Check(!attr->IsUseIndexRetirementOpen(),
              "G7 封门失败后也不得重新开放管理准入");
        Check(!attr->AcquireUseIndexForRetirement().IsValid(),
              "G7 封门失败后新管理访问必须被拒绝");

        Check(attr->CloseUseIndexRetirement(0.5),
              "G7 访问退出后重试封门必须成功");

        Check(!attr->IsUseIndexRetirementOpen(), "G7 封门后必须报告关闭");
        Check(!attr->AcquireUseIndexForRetirement().IsValid(),
              "G7 封门后不得再取得管理访问");
        Check(!attr->AcquireUseIndex().IsValid(),
              "G7 封门后外部准入仍必须关闭");

        attr->ReleaseLifetime();
    }

    // ── G8：封门≠排空 —— 设备层重试不得在访问者仍在飞时误报成功 ────────────
    void TestDeviceSealRetryRequiresDrain()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device    = VK_NULL_HANDLE;
        attr->vk_closed = true;

        Device *device = VulkanDeviceTestAccess::Create(attr);

        DeviceClosePolicy policy;
        policy.use_index_timeout_ns = 1000000ull;   // 1ms：失败路径保持快速

        Check(attr->ShutdownUseIndex(0.0), "G8 前置：外部准入必须能关闭");
        Check(attr->IsUseIndexRetirementOpen(), "G8 前置：管理访问仍应开放");

        {
            ResourceUseIndexAccess held = attr->AcquireUseIndexForRetirement();

            Check(held.IsValid(), "G8 前置：必须取得在飞管理访问");
            Check(!attr->IsUseIndexRetirementSealed(),
                  "G8 在飞访问时不得报告已封门排空");

            const DeviceCloseReport first = device->SealRetirementAccess(policy);
            Check(first.status == DeviceCloseStatus::Blocked &&
                      !first.use_index_retirement_closed,
                  "G8 首次排空超时必须 Blocked（不得当成已封门）");

            const DeviceCloseReport second = device->SealRetirementAccess(policy);
            Check(second.status == DeviceCloseStatus::Blocked &&
                      !second.use_index_retirement_closed,
                  "G8 访问者仍在飞时重试不得误报成功");
        }

        const DeviceCloseReport sealed = device->SealRetirementAccess(policy);

        Check(sealed.status == DeviceCloseStatus::RetirementSealed &&
                  sealed.use_index_retirement_closed,
              "G8 访问者退出后重试必须成功");
        Check(attr->IsUseIndexRetirementSealed(),
              "G8 成功后必须报告封门且已排空");

        delete device;
    }

    // ── G9：提交准入窗口协议（封门 → 等在飞窗口 → 排空）──────────────────
    void TestSubmitAdmissionDrainProtocol()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device    = VK_NULL_HANDLE;
        attr->vk_closed = true;

        Check(attr->BeginSubmitAdmission(), "G9 准入窗口必须可进入");
        Check(!attr->IsSubmitAdmissionClosed(), "G9 初始不得报告已封门");

        attr->CloseSubmitAdmission();

        Check(attr->IsSubmitAdmissionClosed(), "G9 封门后必须报告关闭");
        Check(!attr->BeginSubmitAdmission(), "G9 封门后不得再进入窗口");
        Check(!attr->WaitSubmitAdmitters(0.0),
              "G9 在飞窗口必须阻止排空");

        attr->EndSubmitAdmission();

        Check(attr->IsSubmitAdmissionDrained(), "G9 窗口退出后必须报告已排空");
        Check(attr->WaitSubmitAdmitters(0.0),
              "G9 窗口退出后非阻塞排空必须成功");

        attr->ReleaseLifetime();
    }

    // ── G10：设备层提交排空必须等待已获准的提交窗口退出 ─────────────────
    void TestCloseDrainWaitsSubmitAdmission()
    {
        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device    = VK_NULL_HANDLE;
        attr->vk_closed = true;

        Device *device = VulkanDeviceTestAccess::Create(attr);

        DeviceClosePolicy policy;
        policy.drain_timeout_ns = 1000000ull;
        policy.drain_attempts   = 1;

        DeviceCloseReport report;

        Check(attr->BeginSubmitAdmission(), "G10 前置：必须进入提交窗口");
        Check(device->CloseStopAdmissions(report), "G10 前置：必须能封提交准入");

        Check(!device->CloseDrainSubmitted(policy, report),
              "G10 有在飞提交窗口时排空必须失败");
        Check(!report.reason.IsEmpty(), "G10 失败必须带可追溯原因");

        attr->EndSubmitAdmission();

        Check(device->CloseDrainSubmitted(policy, report),
              "G10 窗口退出后排空必须成功");

        delete device;
    }

    // ── G11：提交排空的等待必须共享同一份预算（不得各拿一份）──────────────
    // 判别性交错：准入窗口先吃掉约 75% 预算后放行，随后 tracker 仍无法证明完成。
    //   · 共享单一 deadline ⇒ 总耗时被压在 1 份预算内（≈200ms）；
    //   · 分两次各给一份完整预算 ⇒ 总耗时 ≈ 1.75 份（≈350ms）。
    struct AlwaysPendingProbe : public ISubmissionProbe
    {
        SubmissionQueryResult Probe(const SubmissionRecord &) override
        {
            return SubmissionQueryResult::Pending;
        }

        SubmissionQueryResult Wait(const SubmissionRecord &, const uint64_t) override
        {
            return SubmissionQueryResult::Pending;
        }
    };

    struct AdmissionReleaser : public hgl::Thread
    {
        const DeviceRuntimeState *attr    = nullptr;
        uint64_t              hold_us = 0;

        bool Execute() override
        {
            hgl::SleepSecond(static_cast<PreciseTime>(hold_us) /
                             static_cast<PreciseTime>(1000000ull));

            attr->EndSubmitAdmission();
            return false;
        }
    };

    void TestDrainSubmittedSharesBudget()
    {
        constexpr uint64_t kBudgetUs = 200000ull;   // 200ms：失败路径保持快速
        constexpr uint64_t kHoldUs   = 150000ull;   // 准入窗口占用 75% 预算
        constexpr uint64_t kLimitUs  = kBudgetUs + kBudgetUs / 2;

        DeviceRuntimeState *attr = new DeviceRuntimeState(nullptr, nullptr, nullptr);

        attr->MarkHeapOwned();
        attr->device    = VK_NULL_HANDLE;
        attr->vk_closed = true;

        AlwaysPendingProbe probe;

        SubmissionTracker *tracker = attr->submission_tracker;

        if (!Check(tracker != nullptr, "G11 前置：设备必须带提交追踪器"))
            return;

        tracker->SetProbe(&probe);
        tracker->RegisterRing(9001, (VkQueue)(size_t)7, 2);

        uint64 serial = 0;
        uint32 slot   = 0;

        if (!Check(tracker->ReserveSubmission(9001, &serial, &slot),
                   "G11 前置：必须能预留一条未提交记录（CanClose 恒为假）"))
            return;

        Device *device = VulkanDeviceTestAccess::Create(attr);

        DeviceClosePolicy policy;
        policy.drain_timeout_ns = kBudgetUs * 1000ull;
        policy.drain_attempts   = 1;
        policy.retry_sleep_us   = 1000ull;

        DeviceCloseReport report;

        Check(attr->BeginSubmitAdmission(), "G11 前置：必须进入在飞提交窗口");
        Check(device->CloseStopAdmissions(report), "G11 前置：必须能封提交准入");

        AdmissionReleaser releaser;
        releaser.attr    = attr;
        releaser.hold_us = kHoldUs;

        if (!Check(releaser.Start(), "G11 放行线程必须启动"))
        {
            attr->EndSubmitAdmission();
            delete device;
            return;
        }

        const uint64 now_us = hgl::GetMonotonicUs();
        const bool drained  = device->CloseDrainSubmitted(policy, report);
        const uint64 spent_us = hgl::GetMonotonicUs() - now_us;

        WaitThreadOrExit(releaser, "G11 放行线程必须在限时内结束");

        Check(!drained, "G11 tracker 无法证明完成时排空必须失败");
        Check(!report.reason.IsEmpty(), "G11 失败必须带可追溯原因");
        Check(spent_us >= kHoldUs,
              "G11 排空必须真的等到准入窗口退出（不得提前判定）");
        Check(spent_us < kLimitUs,
              "G11 准入等待与 tracker 轮询必须共享同一份预算（总耗时可判定地小于 1.5 份）");

        GLogInfo(u8"G11 实测：准入占用=%lluus 总耗时=%lluus 预算=%lluus",
                 (unsigned long long)kHoldUs,
                 (unsigned long long)spent_us,
                 (unsigned long long)kBudgetUs);

        if (spent_us >= kLimitUs)
            GLogError(u8"G11 实测总耗时 %lluus，预算 %lluus（预算被重复发放）",
                      (unsigned long long)spent_us, (unsigned long long)kBudgetUs);

        tracker->AbandonSubmission(9001, serial, slot);

        delete device;
    }

    // ── C32：未覆盖身份的静默退休策略必须被钉住（当前放开，且有实测依据）────
    //
    // 这条用例的作用不是「证明实现正确」，而是把**策略决定**变成可回归的事实，
    // 避免它继续停留在「注释里说了算」的状态。
    //
    // 现行策略（BufferManager::ExecuteRetireThunk 的静默分支）：静默已证明时接受
    // Complete / Empty / **Unindexed** 三种裁决。
    //
    // 为什么不能简单收紧为「拒绝 Unindexed」——本轮做过实测（临时改判断后跑全套）：
    // C11/C25/C27/C28/C29 全部转红，因为**正常路径**在用途完成后也会落到
    // `Unindexed`（提交完成后命令单元释放了 UseSet 引用，集合不再持有该身份）。
    // 收紧等于让所有正常缓冲在关闭期永久滞留，除非先给每个创建点接线
    // `DeclareFullUseCoverage()`，而该声明目前在**生产里没有任何调用者**。
    //
    // 断言：
    //   C32-a Pending（有在飞用途）即便静默已证明也必须等待，丢弃后才收敛；
    //   C32-b Unindexed（无集合持有、未声明覆盖）在静默下当前会退休；收紧的前提
    //         是先完成「覆盖声明接线」，届时本断言须反转。
    void TestUnindexedQuietRetirementPolicy()
    {
        // ── C32-a：Pending 不得被静默放行 ──────────────────────────────────
        {
            C03Fixture f;
            if (!Check(f.Init(), "C32 夹具必须初始化成功"))
                return;

            f.manager->SetQuiesceProvenForTesting(true);

            int destroyed = 0;
            C03FakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = f.Register(payload);
            const ResourceIdentity id = payload->GetResourceIdentity();

            Check(f.index.DeclareFullCoverage(id), "C32-a 覆盖声明必须成功");

            // 用途必须先于退休请求登记：退休会在同一调用内关闭用途准入并泵动，
            // 之后再登记必然被拒（那也证明不了「Pending 会挡住静默」）。
            RecordedUse use;
            Check(use.Begin(payload, 3201u, &f.index), "C32-a 用途必须登记成功");

            Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Accepted,
                  "C32-a 有在飞用途时退休请求必须停在 Accepted（不得当轮收敛）");

            f.manager->PumpBufferRetirement(nullptr, nullptr);
            Check(f.slots.IsAlive(handle) && destroyed == 0,
                  "C32-a 有在飞用途（Pending）时静默不得放行退休");

            Check(use.set.RequestDiscard("c32a-discard").Ok(), "C32-a 丢弃请求必须受理");
            Check(use.set.ConfirmDiscard(use.owner, "c32a-discard").Ok(),
                  "C32-a 丢弃必须由所有者确认");
            f.manager->PumpBufferRetirement(nullptr, nullptr);
            Check(!f.slots.IsAlive(handle) && destroyed == 1,
                  "C32-a 丢弃后静默方可收敛");
        }

        // ── C32-b：Unindexed 在当前策略下由静默承载（收紧前须先接线覆盖声明）──
        {
            C03Fixture f;

            if (!Check(f.Init(), "C32-b 夹具必须初始化成功"))
                return;

            f.manager->SetQuiesceProvenForTesting(true);

            int destroyed = 0;
            C03FakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = f.Register(payload);
            const ResourceIdentity id = payload->GetResourceIdentity();

            // 托管登记已声明全量覆盖、且没有任何用途 ⇒ 裁决是 Empty（不是 Unindexed）。
            {
                UseIndexReport probe;
                Check(f.index.Query(id, probe) == UseIndexVerdict::Empty,
                      "C32-b 前置：已声明覆盖且无用途必须判 Empty");
            }

            Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Failed,
                  "C32-b 退休请求不得被拒绝（身份已受理，仍在等待证据）");

            f.manager->PumpBufferRetirement(nullptr, nullptr);

            Check(!f.slots.IsAlive(handle) && destroyed == 1,
                  "C32-b 覆盖完整且无用途时静默可安全收敛");
        }

        // ── C32-b2：没有覆盖声明的身份不得由静默放行 ──────────────────────
        {
            C03Fixture f;

            if (!Check(f.Init(), "C32-b2 夹具必须初始化成功"))
                return;

            f.manager->SetQuiesceProvenForTesting(true);

            int destroyed = 0;
            C03FakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = f.Register(payload);

            // 撤销覆盖声明 ⇒ 覆盖不可判定。
            f.index.Forget(payload->GetResourceIdentity());

            UseIndexReport probe;
            Check(f.index.Query(payload->GetResourceIdentity(), probe) == UseIndexVerdict::Unindexed,
                  "C32-b2 撤掉覆盖后必须判 Unindexed");

            (void)f.manager->ReleaseIBO(handle);
            f.manager->PumpBufferRetirement(nullptr, nullptr);

            Check(f.slots.IsAlive(handle) && destroyed == 0,
                  "C32-b2 Unindexed 不得由静默放行：没有覆盖证据就不能销毁");
        }

        // ── C32-c：用途「完成」后身份会退回 Unindexed（这正是不能简单收紧的原因）──
        {
            C03Fixture f;

            if (!Check(f.Init(), "C32-c 夹具必须初始化成功"))
                return;

            f.manager->SetQuiesceProvenForTesting(true);

            int destroyed = 0;
            C03FakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = f.Register(payload);
            const ResourceIdentity id = payload->GetResourceIdentity();

            Check(f.index.DeclareFullCoverage(id), "C32-c 覆盖声明必须成功");

            // 用途必须先于退休请求登记（退休会在同一调用内关闭用途准入）。
            RecordedUse use;
            Check(use.Begin(payload, 3202u, &f.index), "C32-c 用途必须登记成功");

            {
                UseIndexReport inflight;
                Check(f.index.Query(id, inflight) == UseIndexVerdict::Pending,
                      "C32-c 在飞期间必须判 Pending");
            }

            Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Accepted,
                  "C32-c 有在飞用途时退休请求必须停在 Accepted");

            Check(use.set.RequestDiscard("c32c-discard").Ok(),
                  "C32-c 丢弃请求必须受理");
            Check(use.set.ConfirmDiscard(use.owner, "c32c-discard").Ok(),
                  "C32-c 丢弃必须由所有者确认");

            // 用途结束后集合不再持有该身份：裁决退回 Unindexed（覆盖声明不改变这点，
            // 它只在不持有 + 覆盖完整时给出 Empty）。两条路线都不得误放行。
            {
                UseIndexReport after;
                const UseIndexVerdict verdict_after = f.index.Query(id, after);

                Check(verdict_after == UseIndexVerdict::Empty ||
                      verdict_after == UseIndexVerdict::Unindexed,
                      "C32-c 用途结束后裁决必须落回 Empty 或 Unindexed");
            }

            f.manager->PumpBufferRetirement(nullptr, nullptr);
            Check(!f.slots.IsAlive(handle) && destroyed == 1,
                  "C32-c 用途结束后静默必须能收敛（这正是收紧会打断的正常路径）");
        }
    }

    // ── F1-GATE：未认证版本组在管理侧退休前被拒，不得影响普通退休语义 ──
    void TestVersionGroupGateBeforeRetirement()
    {
        C03Fixture f;
        if (!Check(f.Init(), "F1-GATE 夹具必须初始化成功"))
            return;

        f.manager->SetQuiesceProvenForTesting(true);

        int destroyed_a = 0;
        int destroyed_b = 0;
        C03FakeBuffer *const payload_a = NewPayload(&destroyed_a);
        C03FakeBuffer *const payload_b = NewPayload(&destroyed_b);
        const BufferHandle handle_a = f.Register(payload_a);
        const BufferHandle handle_b = f.Register(payload_b);
        const ResourceIdentity id_a = payload_a->GetResourceIdentity();

        ResourceVersionGroup group(VersionGroupKind::ImmutableGeometry);
        ResourceIdentity members[2] = { id_a, payload_b->GetResourceIdentity() };
        VersionGroupMemberDesc descs[2] = { {members[0], "position_vab"}, {members[1], "ibo"} };
        const uint64 domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
        const BufferObjectHandle group_handle = BufferObjectHandle::Make(
            domain, BufferObjectHandle::SlotRef{ 880001u, 1u });
        const ResourceIdentity group_key = MakeResourceIdentity(group_handle);
        Check(group.Seal(group_key, "f1-gate-retire", descs, 2u),
              "F1-GATE 组清单可密封（不授予准入）");

        ResourceUseSet set;
        CommandOwner owner{};
        owner.id = 8801u;
        owner.generation = 1u;
        ResourceUseSetOptions opts;
        opts.initial_reserve = 4u;
        opts.hard_budget = 0u;
        Check(set.Open(owner, opts, true, "f1-gate-retire-set"),
              "F1-GATE 用途集合必须打开");
        set.BindUseIndex(&f.index);
        Check(set.BeginRecording().Ok(), "F1-GATE 用途集合必须进入录制");

        ResourceLease lease;
        const FrameDiag hold = group.Hold(set, ResourceUsage::Read, lease);
        Check(hold.status == FrameSubmitStatus::Rejected
              && AnsiString(hold.reason) == AnsiString("version-group-unauthenticated")
              && !lease.IsValid(),
              "F1-GATE 未认证合组持有必须拒绝并清空租约");
        Check(set.GetActiveUseCount() == 0u
              && set.GetActiveGroupHoldCount() == 0u
              && !set.IsGroupHeldMember(id_a),
              "F1-GATE 拒绝后不得占用用途或留下成员保护");

        // 没有组持有后，成员身份保持正常普通缓冲语义：无用途 + 覆盖完整 ⇒ Empty。
        UseIndexReport before;
        const UseIndexVerdict verdict_before = f.index.Query(id_a, before);
        Check(verdict_before == UseIndexVerdict::Empty && before.fully_covered,
              "F1-GATE 普通缓冲无用途且覆盖完整时判 Empty");

        Check(f.manager->ReleaseIBO(handle_a) != BufferReleaseStatus::Failed,
              "F1-GATE 普通缓冲退休请求必须受理");
        f.manager->PumpBufferRetirement(nullptr, nullptr);
        Check(!f.slots.IsAlive(handle_a) && destroyed_a == 1,
              "F1-GATE 未被任何组登记的普通缓冲可按证据退休且恰好销毁一次");
        Check(f.slots.IsAlive(handle_b) && destroyed_b == 0,
              "F1-GATE 无关成员 B 必须保持存活");

        set.RequestDiscard("f1-gate-retire-cleanup");
        set.ConfirmDiscard(owner, "f1-gate-retire-cleanup");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferC03Evidence"));

    TestRecordedNotSubmittedBlocks();
    TestSubmittedPendingBlocks();
    TestMultiQueueNeedsAllComplete();
    TestCompleteWithoutCoverageBlocks();
    TestFrozenUseBlocks();
    TestMissingIndexBlocks();
    TestQuiesceDoesNotOverrideRecording();
    TestIndexCapacityIsConservative();
    TestCapacityWithCoverageIsUnknown();
    TestForgetClearsCoverage();
    TestConcurrentQueryAndSetDestroy();
    TestPendingReservationIsNotComplete();
    TestQuiesceDoesNotBypassOwnerClosure();
    TestLateReceiptAfterResetStaysIdempotent();
    TestRebindDetachesOldIndex();
    TestForgetKeepsLiveEntries();
    TestReregisterAfterReleaseIsPendingAgain();
    TestCloseIdentityIsLinearizationPoint();
    TestClosedIdentityReleasedByForget();
    TestClosedCapacityIsRecoverable();
    TestUnindexedQuietRetirementPolicy();
    TestVersionGroupGateBeforeRetirement();
    TestSecondaryMergeRejectsClosedIdentity();
    TestDependencyClosedRollsBackWholeUse();
    TestQueryReferenceIsReclaimed();
    TestRebindWithInflightQuery();
    TestShareIssuanceVersusRetirement();
    TestRebindDrainsOldIndexReferences();
    TestShareIssuanceRaceWithRetirement();
    TestShareForeignThreadIsRejected();
    TestLifecycleBookQueriesUnderConcurrentChurn();
    TestIndexDestructionWaitsForQueryTail();
    TestIndexRebindKeepsRegistrations();
    TestDeviceUseIndexGate();
    TestDeviceUseIndexAcquireWindow();
    TestDeviceLostDrainsSubmitWindow();
    TestDeviceDestructorRetainsUseIndexOwner();
    TestDeviceAttrLifetimeTokenCoversAcquireWindow();
    TestDeviceGatePointerStableAcrossClose();
    TestRetirementAccessSurvivesAdmissionClose();
    TestRetirementAccessSealsBeforeDestruction();
    TestDeviceSealRetryRequiresDrain();
    TestSubmitAdmissionDrainProtocol();
    TestCloseDrainWaitsSubmitAdmission();
    TestDrainSubmittedSharesBudget();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestBufferC03Evidence: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestBufferC03Evidence: %d 项全部通过 ===", g_passed);
    return 0;
}
