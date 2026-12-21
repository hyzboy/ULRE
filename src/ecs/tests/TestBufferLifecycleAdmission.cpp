// TestBufferLifecycleAdmission.cpp —— 退休受理的准入、返回契约与域身份
//
// 覆盖审查发现的三类问题（均通过生产 BufferManager / 依赖图 / 槽表到达）：
//   A1 受理退休后，新依赖者不得再挂到该身份（闭入必须与受理同一边界）；
//   A2 带凭据入口在“已受理但仍在等份额”时不得返回“未改变状态”的拒绝码；
//   A3 其他管理域的存活句柄不得被本域报告成已释放；
//   A4 未登记的兼容路径不得绕过依赖闭入；
//   A5 未分配 Buffer 域时，关域原因不得谎称 Buffer 域被占用阻塞。
//
// 纯 CPU：不创建 GPU 设备。

#include <hgl/scene/mesh/Primitive.h>
#include <hgl/render/vulkan/buffer/IndexBuffer.h>
#include <hgl/render/vulkan/buffer/BufferOwner.h>
#include <hgl/render/vulkan/GeometryBufferAllocator.h>
#include <hgl/render/vulkan/DeferredRetirementQueue.h>
#include <hgl/render/vulkan/ResourceRetirementRing.h>
#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/scene/core/BufferLifecycleBook.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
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
using namespace hgl::scene;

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
            GLogError(u8"TestBufferLifecycleAdmission 失败: %s", what);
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

    struct AdmFakeBuffer : BufferOwner
    {
        int *destroy_counter = nullptr;

        AdmFakeBuffer(int *counter)
            : destroy_counter(counter)
        {
            buffer_kind = BufferKind::Index;
        }

        ~AdmFakeBuffer() override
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
    static AdmFakeBuffer * NewPayload(int *counter)
    {
        return new AdmFakeBuffer(counter);
    }

    struct AdmFixture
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

        AdmFixture()
            : ring(slots, retirement_queue, false)
        {
        }

        ~AdmFixture()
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

    /// 一条已录制（尚未提交）的命令单元，登记了该缓冲的本体用途。
    struct AdmRecordedUse
    {
        ResourceUseSet set;
        CommandOwner   owner{};

        bool Begin(const BufferOwner *payload, const uint64 owner_id, ResourceUseIndex *index)
        {
            owner.id         = owner_id;
            owner.generation = 1;

            if (!set.Open(owner, 8u, true, "adm-test"))
                return false;

            set.BindUseIndex(index);

            if (!set.BeginRecording().Ok())
                return false;

            ResourceLease lease;
            lease.Clear();

            return set.AddUse(payload->GetResourceIdentity(), ResourceUsage::Read, lease).Ok();
        }
    };

    /// A11：并发登记依赖的观察者。只调用生产 `Add`，不做任何判定。
    struct DepAddWorker : public hgl::Thread
    {
        ResourceDependencyGraph *graph = nullptr;
        ResourceRef dependent;
        ResourceRef target;
        hgl::atom<int> ops{0};

        bool Execute() override
        {
            graph->Add(dependent, target, "a11-race");
            ops.store(ops.load() + 1);
            hgl::SleepSecond(0.0001);
            return true;
        }
    };

    // ── A1：受理退休后不得再登记新依赖 ────────────────────────────────────
    void TestAcceptClosesDependencyAdmission()
    {
        AdmFixture f;

        if (!Check(f.Init(), "A1 夹具必须初始化成功"))
            return;

        int target_destroyed = 0;
        int dependent_destroyed = 0;

        AdmFakeBuffer *const target    = NewPayload(&target_destroyed);
        AdmFakeBuffer *const dependent = NewPayload(&dependent_destroyed);

        const BufferHandle target_handle    = f.Register(target);
        const BufferHandle dependent_handle = f.Register(dependent);

        ResourceHolderShare<BufferTag> share;
        Check(f.manager->AcquireBufferShare(target_handle, share),
              "A1 初始消费者必须取得份额");

        Check(f.manager->ReleaseIBO(target_handle) == BufferReleaseStatus::Accepted,
              "A1 有份额时释放必须被受理");

        // 受理即关闭新依赖：即使份额尚未归还，也不得再挂新依赖者。
        const bool added = f.graph.Add(ResourceRef::Of(dependent_handle),
                                       ResourceRef::Of(target_handle),
                                       "a1-after-accept");

        Check(!added, "A1 受理退休后新依赖必须被拒绝");

        // 既有份额仍可归还，随后必须收敛。
        Check(share.Release() == HolderReleaseStatus::ReleasedLast ||
              share.Release() == HolderReleaseStatus::Released,
              "A1 既有份额必须仍可归还");

        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(target_handle) && target_destroyed == 1,
              "A1 归还后目标必须恰好销毁一次");
        Check(f.slots.IsAlive(dependent_handle) && dependent_destroyed == 0,
              "A1 未受影响的依赖者不得被连带销毁");
    }

    // ── A2：带凭据入口不得在“已受理”时返回“未改变状态” ────────────────────
    void TestCredentialResultMatchesStateChange()
    {
        AdmFixture f;

        if (!Check(f.Init(), "A2 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        AdmFakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle handle = f.Register(payload);

        ResourceHolderShare<BufferTag> share;
        Check(f.manager->AcquireBufferShare(handle, share), "A2 取得份额");

        const BufferRetireRing::RetireResult result =
            f.manager->RetireIBO(handle, MakeToken(1u, 1u), "a2-accepted-pending");

        Check(result != BufferRetireRing::RetireResult::RejectedDependents,
              "A2 已受理时不得返回“仍有依赖者未改变状态”");
        Check(result != BufferRetireRing::RetireResult::RejectedQueue,
              "A2 已受理时不得返回“队列预留失败未改变状态”");

        Check(f.book.IsRetireRequested(handle),
              "A2 返回码必须与“已受理退休意图”一致");
        Check(f.slots.IsAlive(handle) && destroyed == 0,
              "A2 受理不等于失效");

        share.Release();
        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(!f.slots.IsAlive(handle) && destroyed == 1,
              "A2 阻塞解除后必须恰好销毁一次");
    }

    // ── A3：错误管理域的存活句柄不得报告为已释放 ──────────────────────────
    void TestForeignDomainNotReportedReleased()
    {
        AdmFixture f;
        AdmFixture other;

        if (!Check(f.Init(), "A3 主夹具初始化"))
            return;

        if (!Check(other.Init(), "A3 第二域夹具初始化"))
            return;

        int destroyed = 0;
        AdmFakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle foreign = other.Register(payload);

        Check(foreign.IsValid() && other.slots.IsAlive(foreign),
              "A3 第二域身份必须存活");

        const BufferReleaseStatus status = f.manager->ReleaseIBO(foreign);

        Check(status == BufferReleaseStatus::Failed,
              "A3 外域句柄必须被拒绝（不是已释放）");
        Check(other.slots.IsAlive(foreign) && destroyed == 0,
              "A3 外域身份与载荷必须保持存活");
    }

    // ── A4：未登记的兼容路径仍须尊重依赖闭入 ──────────────────────────────
    void TestLegacyPathHonoursDependencies()
    {
        AdmFixture f;

        if (!Check(f.Init(), "A4 夹具必须初始化成功"))
            return;

        int target_destroyed = 0;
        int dependent_destroyed = 0;

        AdmFakeBuffer *const target    = NewPayload(&target_destroyed);
        AdmFakeBuffer *const dependent = NewPayload(&dependent_destroyed);

        // 绕过生命周期簿直接登记（模拟旧路径/外部直连槽表）。
        const BufferHandle target_handle    = CommitBufferRegistration(f.slots, target);
        const BufferHandle dependent_handle = CommitBufferRegistration(f.slots, dependent);

        Check(target_handle.IsValid() && dependent_handle.IsValid(),
              "A4 旧路径登记必须成功");

        Check(f.graph.Add(ResourceRef::Of(dependent_handle),
                          ResourceRef::Of(target_handle), "a4-legacy"),
              "A4 依赖边必须登记成功");

        f.manager->SetQuiesceProvenForTesting(true);

        const BufferReleaseStatus status = f.manager->ReleaseIBO(target_handle);

        Check(status == BufferReleaseStatus::Failed,
              "A4 仍有依赖者时旧路径不得退休");
        Check(f.slots.IsAlive(target_handle) && target_destroyed == 0,
              "A4 依赖未解除时必须保留目标");
    }

    // ── A5：未分配 Buffer 域时关域原因不得谎称 Buffer 域阻塞 ──────────────
    void TestUnboundDomainCloseReason()
    {
        GraphicsContext graphics(nullptr);

        ResourceCloseBlockage out;
        AnsiString reason;

        (void)graphics.ContributorCloseDomains(out, reason);

        Check(!reason.Contains("Buffer domain close blocked"),
              "A5 未分配 Buffer 域时不得报告 Buffer 域被阻塞");
        Check(out.pending_release_tasks == 0 &&
              out.borrow_slots == 0 &&
              out.dependency_leases == 0,
              "A5 未分配 Buffer 域时不得凭空产生占用计数");
    }

    // ── A6：图关闭票据分配失败 ⇒ 受理仍然闭入，责任保留可重试 ───────────────
    void TestAcceptClosesAdmissionWithoutTicket()
    {
        AdmFixture f;

        if (!Check(f.Init(), "A6 夹具必须初始化成功"))
            return;

        int destroyed = 0;
        AdmFakeBuffer *const payload = NewPayload(&destroyed);
        const BufferHandle target = f.Register(payload);

        int dependent_destroyed = 0;
        AdmFakeBuffer *const dependent_payload = NewPayload(&dependent_destroyed);
        const BufferHandle dependent = f.Register(dependent_payload);

        ResourceHolderShare<BufferTag> share;
        Check(f.manager->AcquireBufferShare(target, share), "A6 取得份额");

        Check(f.graph.SetClosingCapacityForTesting(0), "A6 关闭票据容量必须可置零");

        Check(f.book.RequestRetirement(target, f.manager) == BufferLifecycleAccept::Accepted,
              "A6 票据容量不足时仍须受理");

        Check(!f.graph.Add(ResourceRef::Of(dependent), ResourceRef::Of(target), "a6-no-ticket"),
              "A6 票据分配失败时新依赖仍必须被拒绝");

        Check(f.book.IsRetireRequested(target), "A6 受理状态必须保留");
        Check(f.book.PendingCount() == 1u, "A6 责任必须保留");
        Check(f.slots.IsAlive(target) && destroyed == 0, "A6 受理不等于失效");

        Check(share.Release() == HolderReleaseStatus::ReleasedLast ||
              share.Release() == HolderReleaseStatus::Released,
              "A6 份额必须可归还");

        f.manager->SetQuiesceProvenForTesting(true);
        f.manager->PumpBufferRetirement(nullptr, nullptr);

        Check(f.slots.IsAlive(target) && destroyed == 0,
              "A6 无法取得关闭票据时不得销毁目标");
        Check(f.slots.IsAlive(dependent) && dependent_destroyed == 0,
              "A6 未受影响的依赖者不得被连带销毁");
    }

    // ── A7：旧路径不得在仍有登记用途时静默退休 ─────────────────────────────
        //
        // LegacyRelease 过去只拒绝索引 Unknown，Pending（仍被命令单元持有）会被
        // 静默放行，等于用设备空闲覆盖了 CPU 侧用途证据。
        void TestLegacyPathRejectsLiveUses()
        {
            AdmFixture f;

            if (!Check(f.Init(), "A7 夹具必须初始化成功"))
                return;

            int destroyed = 0;
            AdmFakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = CommitBufferRegistration(f.slots, payload);

            Check(handle.IsValid(), "A7 旧路径登记必须成功");
            Check(f.index.DeclareFullCoverage(payload->GetResourceIdentity()),
                  "A7 覆盖声明必须成功");

            AdmRecordedUse use;
            Check(use.Begin(payload, 7001u, &f.index), "A7 用途必须登记成功");

            f.manager->SetQuiesceProvenForTesting(true);

            Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Released,
                  "A7 旧路径不得在仍有登记用途时静默退休");
            Check(f.slots.IsAlive(handle) && destroyed == 0,
                  "A7 仍有用途时必须保留身份与载荷");
        }

        // ── A8：没有用途索引不得被当成「没有用途」 ─────────────────────────────
        void TestLegacyPathWithoutIndexIsClosed()
        {
            AdmFixture f;

            if (!Check(f.Init(), "A8 夹具必须初始化成功"))
                return;

            f.manager->SetBufferUseIndexForTesting(nullptr);

            int destroyed = 0;
            AdmFakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = CommitBufferRegistration(f.slots, payload);

            Check(handle.IsValid(), "A8 旧路径登记必须成功");

            f.manager->SetQuiesceProvenForTesting(true);

            Check(f.manager->ReleaseIBO(handle) != BufferReleaseStatus::Released,
                  "A8 无用途索引时旧路径不得退休（无法证明无用途）");
            Check(f.slots.IsAlive(handle) && destroyed == 0,
                  "A8 无用途索引时必须保留身份与载荷");

            Check(f.manager->RetireIBO(handle, MakeToken(1u, 1u), "a8-no-index") !=
                      BufferRetireRing::RetireResult::Retired,
                  "A8 无用途索引时带凭据路径不得退休");
            Check(f.slots.IsAlive(handle) && destroyed == 0,
                  "A8 带凭据路径无证据时必须保留载荷");
        }

        // ── A9：受理退休后不得再发行新份额 ────────────────────────────────────
        void TestAcceptRejectsNewShares()
        {
            AdmFixture f;

            if (!Check(f.Init(), "A9 夹具必须初始化成功"))
                return;

            int destroyed = 0;
            AdmFakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = f.Register(payload);

            ResourceHolderShare<BufferTag> first;
            Check(f.manager->AcquireBufferShare(handle, first), "A9 初始份额必须可取得");

            Check(f.manager->ReleaseIBO(handle) == BufferReleaseStatus::Accepted,
                  "A9 释放必须被受理");
            Check(f.book.IsRetireRequested(handle), "A9 受理状态必须保留");

            ResourceHolderShare<BufferTag> extra;
            Check(!f.manager->AcquireBufferShare(handle, extra),
                  "A9 受理后不得再发行新份额");
            Check(f.slots.IsAlive(handle) && destroyed == 0,
                  "A9 拒绝新份额不得影响身份与载荷");

            first.Release();
            f.manager->SetQuiesceProvenForTesting(true);
            f.manager->PumpBufferRetirement(nullptr, nullptr);

            Check(!f.slots.IsAlive(handle) && destroyed == 1,
                  "A9 份额归还后必须恰好销毁一次");
    }

    // ── A10：闭入快照随受理生效，且回收后不得残留导致溢出 ──────────────────
    //
    // 快照按身份保存「已闭入」。若退休/回滚时不撤销，条目会随身份换代累积，
    // 越过上限后探针将对**所有**引用都答「已闭入」，等于冻结整张依赖图。
    void TestClosingSnapshotDoesNotLeak()
    {
        AdmFixture f;

        if (!Check(f.Init(), "A10 夹具必须初始化成功"))
            return;

        constexpr int kCycles = 300;   // > BufferLifecycleBook 的闭入快照上限

        int retired = 0;

        for (int i = 0; i < kCycles; ++i)
        {
            int destroyed = 0;
            AdmFakeBuffer *const payload = NewPayload(&destroyed);
            const BufferHandle handle = f.Register(payload);

            if (!Check(handle.IsValid(), "A10 登记必须成功"))
                return;

            const BufferReleaseStatus status = f.manager->ReleaseIBO(handle);

            // 静默已证明且无用途/依赖 ⇒ 可能当场退休（Released）；否则先受理。
            if (status != BufferReleaseStatus::Accepted &&
                status != BufferReleaseStatus::Released)
            {
                Check(false, "A10 释放必须被受理或当场退休");
                return;
            }

            f.manager->SetQuiesceProvenForTesting(true);
            f.manager->PumpBufferRetirement(nullptr, nullptr);

            if (!f.slots.IsAlive(handle) && destroyed == 1)
                ++retired;
        }

        Check(retired == kCycles, "A10 每一轮必须恰好退休一次");

        // 全部回收后，两个与历史无关的新身份必须仍能建立依赖：
        // 否则说明闭入快照已溢出，探针在无差别拒绝所有新依赖。
        int a_destroyed = 0;
        int b_destroyed = 0;

        AdmFakeBuffer *const a = NewPayload(&a_destroyed);
        AdmFakeBuffer *const b = NewPayload(&b_destroyed);

        const BufferHandle a_handle = f.Register(a);
        const BufferHandle b_handle = f.Register(b);

        Check(a_handle.IsValid() && b_handle.IsValid(), "A10 新身份必须登记成功");
        Check(f.graph.Add(ResourceRef::Of(b_handle), ResourceRef::Of(a_handle), "a10-fresh"),
              "A10 回收后新身份之间必须仍可建立依赖（快照不得溢出）");
        Check(a_destroyed == 0 && b_destroyed == 0,
              "A10 建立依赖不得销毁载荷");
    }

    // ── A11：受理之后的新依赖在任何交错下都必须被拒绝 ──────────────────────
    //
    // 说明：本用例只验证「受理后的最终结论」，并用有限轮次观察并发；它不能证明
    // 探针与受理之间不存在数据竞争 —— 该结论由闭入快照的独立同步边界提供。
    void TestAcceptClosesAdmissionUnderContention()
    {
        AdmFixture f;

        if (!Check(f.Init(), "A11 夹具必须初始化成功"))
            return;

        int target_destroyed = 0;
        int worker_dep_destroyed = 0;
        int late_dep_destroyed = 0;

        AdmFakeBuffer *const target = NewPayload(&target_destroyed);
        AdmFakeBuffer *const worker_dep = NewPayload(&worker_dep_destroyed);
        AdmFakeBuffer *const late_dep = NewPayload(&late_dep_destroyed);

        const BufferHandle target_handle = f.Register(target);
        const BufferHandle worker_dep_handle = f.Register(worker_dep);
        const BufferHandle late_dep_handle = f.Register(late_dep);

        if (!Check(target_handle.IsValid() && worker_dep_handle.IsValid() &&
                       late_dep_handle.IsValid(),
                   "A11 身份必须登记成功"))
            return;

        DepAddWorker worker;
        worker.graph     = &f.graph;
        worker.dependent = ResourceRef::Of(worker_dep_handle);
        worker.target    = ResourceRef::Of(target_handle);

        if (!Check(worker.Start(), "A11 并发登记线程必须启动"))
            return;

        hgl::SleepSecond(0.01);

        Check(f.manager->ReleaseIBO(target_handle) == BufferReleaseStatus::Accepted,
              "A11 释放必须被受理");

        // 受理之后引入一个此前未登记的依赖者：必须被拒绝。
        Check(!f.graph.Add(ResourceRef::Of(late_dep_handle), ResourceRef::Of(target_handle),
                           "a11-after-accept"),
              "A11 受理后新依赖必须被拒绝");

        StopThreadOrExit(worker, "A11 并发登记线程必须在限时内结束");

        Check(worker.ops.load() > 0, "A11 并发线程必须实际执行过登记");
        Check(f.slots.IsAlive(target_handle) && target_destroyed == 0,
              "A11 受理后目标必须仍然存活");
        Check(f.slots.IsAlive(worker_dep_handle) && worker_dep_destroyed == 0,
              "A11 并发依赖者不得被连带销毁");
        Check(f.slots.IsAlive(late_dep_handle) && late_dep_destroyed == 0,
              "A11 被拒依赖者不得被连带销毁");
    }

    // ── A12：错类型 / 外域不得返回「身份已死」── ───────────────────────────
    //
    // RejectedStale 的语义是「句柄已失效，未做任何事」，调用方据此认为责任结束。
    // 错类型与外域都还活着，把它们报成 stale 会让派发方丢掉唯一的退休责任。
    void TestRejectedStaleOnlyMeansDead()
    {
        AdmFixture f;
        AdmFixture other;

        if (!Check(f.Init(), "A12 主夹具初始化"))
            return;

        if (!Check(other.Init(), "A12 第二域夹具初始化"))
            return;

        int ibo_destroyed = 0;
        AdmFakeBuffer *const payload = NewPayload(&ibo_destroyed);
        const BufferHandle ibo = f.Register(payload);

        Check(ibo.IsValid(), "A12 身份必须登记成功");

        // 错类型：把 IBO 当作 VertexAttribBuffer 退休。类型不符，但身份仍然存活。
        Check(f.manager->RetireVertexAttribBuffer(ibo, MakeToken(1u, 1u), "a12-wrong-kind") !=
                  BufferRetireRing::RetireResult::RejectedStale,
              "A12 错类型不得报告为身份已死");
        Check(f.slots.IsAlive(ibo) && ibo_destroyed == 0,
              "A12 错类型不得失效身份或销毁载荷");

        // 外域：另一个管理上下文里的存活句柄。
        int foreign_destroyed = 0;
        AdmFakeBuffer *const foreign_payload = NewPayload(&foreign_destroyed);
        const BufferHandle foreign = other.Register(foreign_payload);

        Check(f.manager->RetireIBO(foreign, MakeToken(1u, 1u), "a12-foreign") !=
                  BufferRetireRing::RetireResult::RejectedStale,
              "A12 外域句柄不得报告为身份已死");
        Check(other.slots.IsAlive(foreign) && foreign_destroyed == 0,
              "A12 外域身份与载荷必须保持存活");

        // 本域但不认识（未登记）的句柄同样不是「已死」。
        BufferSlotMap unrelated_slots;
        const uint64 unrelated_domain = GetResourceDomainRegistry().Allocate(
            ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));
        Check(unrelated_domain != 0 && unrelated_slots.BindDomain(unrelated_domain),
              "A12 第三域必须可绑定");

        int unknown_destroyed = 0;
        AdmFakeBuffer *const unknown_payload = NewPayload(&unknown_destroyed);
        const BufferHandle unknown = CommitBufferRegistration(unrelated_slots, unknown_payload);

        Check(unknown.IsValid(), "A12 第三域登记必须成功");
        Check(f.manager->RetireIBO(unknown, MakeToken(1u, 1u), "a12-unknown-domain") !=
                  BufferRetireRing::RetireResult::RejectedStale,
              "A12 其它域句柄不得报告为身份已死");
        Check(unrelated_slots.IsAlive(unknown) && unknown_destroyed == 0,
              "A12 其它域身份必须保持存活");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestBufferLifecycleAdmission"));

    TestAcceptClosesDependencyAdmission();
    TestCredentialResultMatchesStateChange();
    TestForeignDomainNotReportedReleased();
    TestLegacyPathHonoursDependencies();
    TestUnboundDomainCloseReason();
    TestAcceptClosesAdmissionWithoutTicket();
    TestLegacyPathRejectsLiveUses();
    TestLegacyPathWithoutIndexIsClosed();
    TestAcceptRejectsNewShares();
    TestClosingSnapshotDoesNotLeak();
    TestAcceptClosesAdmissionUnderContention();
    TestRejectedStaleOnlyMeansDead();

    if (g_failed != 0)
    {
        GLogError(u8"=== TestBufferLifecycleAdmission: %d 项失败 / %d 项检查 ===",
                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestBufferLifecycleAdmission: %d 项全部通过 ===", g_passed);
    return 0;
}
