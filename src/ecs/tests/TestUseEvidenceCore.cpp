// TestUseEvidenceCore.cpp —— 用途证据核心（设备无关）快速用例
//
// 这组用例只链接 `ULRE.Render.Vulkan.UseEvidenceCore` + CMCore：不建设备、不链
// ULRE::Engine。核心状态机改动可在此秒级验证，不必重建 SceneGraph/ECS/WorldAssembly。
//
// 冻结以下结论：
//   U1 主身份在登记前已闭入 ⇒ 整次用途被拒绝，且不留槽/租约；
//   U2 闭入与登记失败可以同时发生 ⇒ 任一依赖已闭入即必须整体拒绝并回滚
//      （不能因为登记失败就把闭入结果丢掉）；
//   U3 仅登记失败（无闭入）⇒ 同样 fail-closed：拒绝、整体回滚、不留永久
//      `unproven`；恢复容量后同一身份可重新登记。

#include <hgl/render/vulkan/ResourceUseIndex.h>
#include <hgl/render/vulkan/VKResourceUseSet.h>
#include <hgl/core/ResourceDomain.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/thread/Thread.h>
#include <hgl/time/Time.h>
#include <hgl/io/FileInputStream.h>

#include "TestThreadTeardown.h"
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
using namespace hgl::render;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::render::vulkan;
using hgl::test::WaitThreadOrExit;

namespace
{
    int g_passed = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestUseEvidenceCore 失败: %s", what);
        }
        else
        {
            ++g_passed;
        }

        return ok;
    }

    uint64 g_domain = 0;

    ResourceIdentity MakeKey(const uint32 slot, const uint32 generation = 1)
    {
        const BufferObjectHandle handle = BufferObjectHandle::Make(
            g_domain, BufferObjectHandle::SlotRef{slot, generation});

        return MakeResourceIdentity(handle);
    }

    /// 独立命令所有者的用途集合。
    struct UseSet
    {
        ResourceUseSet set;
        CommandOwner   owner{};

        bool Open(ResourceUseIndex *index, const uint64 owner_id)
        {
            owner.id         = owner_id;
            owner.generation = 1;

            if (!set.Open(owner, 8u, true, "use-evidence-core"))
                return false;

            set.BindUseIndex(index);

            return set.BeginRecording().Ok();
        }
    };

    bool ReadSourceFile(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream in(path);

        if (!in || in->GetSize() <= 0)
            return false;

        char  chunk[4096];
        int64 got;

        while ((got = in->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestUseEvidenceCore"));

    g_domain = GetResourceDomainRegistry().Allocate(
        ResourceDomainDesc::CpuOnly(ResourceKind::Buffer));

    if (!Check(g_domain != 0, "U0 必须能分配 CPU 资源域"))
    {
        GLogError(u8"=== TestUseEvidenceCore: 域分配失败 ===");
        return 1;
    }

    // ── U1：主身份在登记前已闭入 ⇒ 拒绝且不留状态 ───────────────────────────
    {
        ResourceUseIndex index;
        UseSet use;

        Check(use.Open(&index, 9101u), "U1 集合必须打开");

        const ResourceIdentity main = MakeKey(1);

        Check(index.CloseIdentity(main), "U1 闭入必须被记录");

        ResourceLease lease;
        const FrameDiag diag = use.set.AddUse(main, ResourceUsage::Read, lease);

        Check(!diag.Ok(), "U1 已闭入的主身份必须拒绝");
        Check(!lease.IsValid(), "U1 拒绝不得交付租约");
        Check(use.set.GetActiveUseCount() == 0u, "U1 拒绝不得留下用途槽");
        Check(index.EntryCount() == 0u, "U1 拒绝不得留下索引项");
    }

    // ── U2：依赖闭入 + 索引容量耗尽（两种失败同时发生）⇒ 整体拒绝 ───────────
    {
        // 容量 1：填充项占满后，本次登记必然因容量失败；闭入表独立，仍能带回
        // “该依赖已闭入”。旧实现遇到 false 直接 continue，会把闭入结果丢掉，
        // 让这次用途被接受 —— 这正是本用例要钉住的缺陷。
        ResourceUseIndex index(1);
        UseSet filler;
        UseSet use;

        Check(filler.Open(&index, 9201u), "U2 填充集合必须打开");
        Check(use.Open(&index, 9202u), "U2 目标集合必须打开");

        ResourceLease filler_lease;
        Check(filler.set.AddUse(MakeKey(2), ResourceUsage::Read, filler_lease).Ok(),
              "U2 填充用途必须登记成功");
        Check(index.EntryCount() == 1u, "U2 索引容量必须已被占满");

        const ResourceIdentity main = MakeKey(3);
        const ResourceIdentity dep  = MakeKey(4);

        Check(index.CloseIdentity(dep), "U2 依赖闭入必须被记录");

        ResourceLease lease;
        const FrameDiag diag =
            use.set.AddUseWithDeps(main, ResourceUsage::Read, &dep, 1u, lease);

        Check(!diag.Ok(), "U2 依赖已闭入时用途必须拒绝（登记失败不得掩盖闭入）");
        Check(!lease.IsValid(), "U2 拒绝不得交付租约");
        Check(use.set.GetActiveUseCount() == 0u, "U2 拒绝不得留下主键或依赖槽");
        Check(index.EntryCount() == 1u, "U2 拒绝后又不得留下本次新增索引项");
    }

    // ── U3：仅登记失败（无闭入）⇒ fail-closed：拒绝并整体回滚 ───────────────
    //
    // 契约 §12.6：登记失败意味着这次用途无法被退休侧看见，命令不得发出。
    // 回滚后不得留下永久 unproven：命令没发出，未登记的用途不存在；留下的
    // 漏账只会让该身份永远无法退休。
    {
        ResourceUseIndex index(1);
        ResourceUseIndex recovered(8);
        UseSet filler;
        UseSet use;

        Check(filler.Open(&index, 9301u), "U3 填充集合必须打开");
        Check(use.Open(&index, 9302u), "U3 目标集合必须打开");

        ResourceLease filler_lease;
        Check(filler.set.AddUse(MakeKey(5), ResourceUsage::Read, filler_lease).Ok(),
              "U3 填充用途必须登记成功");

        const ResourceIdentity main = MakeKey(6);

        ResourceLease lease;
        const FrameDiag diag = use.set.AddUse(main, ResourceUsage::Read, lease);

        Check(!diag.Ok(), "U3 仅登记失败时用途必须拒绝（fail-closed）");
        Check(!lease.IsValid(), "U3 拒绝不得交付租约");
        Check(use.set.GetActiveUseCount() == 0u, "U3 拒绝不得留下用途槽");
        Check(index.EntryCount() == 1u, "U3 拒绝不得增加索引项");

        UseIndexReport report;
        Check(index.Query(main, report) != UseIndexVerdict::Unknown,
              "U3 回滚后不得留下永久 unproven（否则该身份永远无法退休）");
        Check(!report.coverage_lost, "U3 回滚后覆盖不得被标记为丢失");

        // 恢复后可正常使用：换到有容量的索引重新绑定，同一身份必须能登记。
        use.set.BindUseIndex(&recovered);
        Check(recovered.EntryCount() == 0u, "U3 回滚后的集合不得残留登记");

        ResourceLease retry_lease;
        Check(use.set.AddUse(main, ResourceUsage::Read, retry_lease).Ok(),
              "U3 恢复容量后同一身份必须可以重新登记");
        Check(retry_lease.IsValid(), "U3 恢复后必须交付租约");
        Check(recovered.EntryCount() == 1u, "U3 恢复后登记必须落入新索引");
    }

    // ── U4：主身份闭入 + 索引容量耗尽（同时发生）⇒ 拒绝 ─────────────────────
    //
    // 主身份在 `AddUse` 开头有一次提前闭入检查，但它与最终登记不是同一个临界区：
    // 闭入可以发生在两者之间。最终登记同时带回「已闭入」与「容量失败」时，
    // 仍必须拒绝 —— 这条用例用容量耗尽把「登记失败」固定住，只让闭入成为唯一
    // 拒绝依据。
    {
        ResourceUseIndex index(1);
        UseSet filler;
        UseSet use;

        Check(filler.Open(&index, 9401u), "U4 填充集合必须打开");
        Check(use.Open(&index, 9402u), "U4 目标集合必须打开");

        ResourceLease filler_lease;
        Check(filler.set.AddUse(MakeKey(7), ResourceUsage::Read, filler_lease).Ok(),
              "U4 填充用途必须登记成功");

        const ResourceIdentity main = MakeKey(8);

        Check(index.CloseIdentity(main), "U4 主身份闭入必须被记录");
        Check(index.EntryCount() == 1u, "U4 容量必须已被占满");

        ResourceLease lease;
        const FrameDiag diag = use.set.AddUse(main, ResourceUsage::Read, lease);

        Check(!diag.Ok(), "U4 主身份已闭入时用途必须拒绝（容量失败不得掩盖闭入）");
        Check(!lease.IsValid(), "U4 拒绝不得交付租约");
        Check(use.set.GetActiveUseCount() == 0u, "U4 拒绝不得留下用途槽");
        Check(index.EntryCount() == 1u, "U4 拒绝不得增加索引项");
    }

    // ── U5：早期闭入检查通过后、登记前才被受理 + 容量耗尽 ⇒ 整体拒绝 ─────────
    //
    // 这是 U4 未覆盖的窗口：AddUse 的早期 `IsIdentityClosed` 检查已经通过，
    // 退休随后被受理，等到 SyncIndexLocked 登记时才发现闭入（且容量也满）。
    // 用登记前同步点把这段窗口变成确定事件。判据：拒绝、无用途槽、无租约、
    // 索引不新增条目，且该身份因容量失败被标为不可证明（Unknown）。
    {
        ResourceUseIndex index(1);
        UseSet filler;
        UseSet use;

        Check(filler.Open(&index, 9501u), "U5 填充集合必须打开");
        Check(use.Open(&index, 9502u), "U5 目标集合必须打开");

        ResourceLease filler_lease;
        Check(filler.set.AddUse(MakeKey(17), ResourceUsage::Read, filler_lease).Ok(),
              "U5 填充用途必须登记成功");
        Check(index.EntryCount() == 1u, "U5 容量必须已被占满");

        struct Park
        {
            hgl::atom_bool inside{false};
            hgl::atom_bool release{false};
        };

        Park park;

        use.set.SetPreRegisterBarrierForTesting(
            [](void *user)
            {
                Park *const p = static_cast<Park *>(user);
                p->inside = true;

                for (int i = 0; i < 20000 && !p->release.load(); ++i)
                    hgl::SleepSecond(0.0005);
            }, &park);

        const ResourceIdentity main = MakeKey(18);

        struct Adder : public hgl::Thread
        {
            ResourceUseSet *set = nullptr;
            ResourceIdentity key;

            hgl::atom_bool   ok{true};
            hgl::atom_bool   lease_valid{true};

            bool Execute() override
            {
                ResourceLease lease;
                const FrameDiag diag = set->AddUse(key, ResourceUsage::Read, lease);

                ok          = diag.Ok();
                lease_valid = lease.IsValid();
                return false;
            }
        };

        Adder adder;
        adder.set = &use.set;
        adder.key = main;

        Check(adder.Start(), "U5 登记线程必须启动");

        for (int i = 0; i < 20000 && !park.inside.load(); ++i)
            hgl::SleepSecond(0.0005);

        if (!Check(park.inside.load(), "U5 登记必须停在早期检查之后、索引登记之前"))
        {
            park.release = true;
            WaitThreadOrExit(adder, "U5 登记线程收尾");
            use.set.SetPreRegisterBarrierForTesting(nullptr, nullptr);
        }
        else
        {
            // 窗口内受理退休：早期检查已经通过，登记时才会看到闭入。
            Check(index.CloseIdentity(main), "U5 窗口内闭入必须被记录");

            park.release = true;
            WaitThreadOrExit(adder, "U5 登记线程必须在限时内结束");

            Check(!adder.ok.load(), "U5 闭入与容量失败并存时必须整体拒绝");
            Check(!adder.lease_valid.load(), "U5 拒绝不得交付租约");
            Check(use.set.GetActiveUseCount() == 0u, "U5 拒绝不得留下用途槽");
            Check(index.EntryCount() == 1u, "U5 拒绝不得增加索引项");

            UseIndexReport report;
            Check(index.Query(main, report) == UseIndexVerdict::Unindexed,
                  "U5 回滚后不得留下永久 unproven（未登记用途不存在）");
            Check(!report.coverage_lost, "U5 回滚后覆盖不得被标记为丢失");

            use.set.SetPreRegisterBarrierForTesting(nullptr, nullptr);
        }
    }

    // ── A6：登记分配失败（异常分支）必须 fail-closed 并回滚 ──────────────────
    //
    // 容量耗尽与分配失败在 Register 里是**两个不同分支**：前者先判 capacity_limit，
    // 后者在 Reserve/Add 抛异常。用容量用例无法证明异常分支，因此这里用注入。
    // 契约 §12.6：两条分支都必须拒绝本次用途并整体回滚；命令不发出，回滚后
    // 不得留下永久 unproven（否则该身份永远无法退休）。
    {
        ResourceUseIndex index(8);
        UseSet use;

        Check(use.Open(&index, 9601u), "A6 集合必须打开");

        index.SetAllocationFailureForTesting(true);

        const ResourceIdentity key = MakeKey(21);

        ResourceLease lease;
        const FrameDiag diag = use.set.AddUse(key, ResourceUsage::Read, lease);

        Check(!diag.Ok(), "A6 分配失败必须拒绝本次用途（fail-closed）");
        Check(!lease.IsValid(), "A6 拒绝不得交付租约");
        Check(use.set.GetActiveUseCount() == 0u, "A6 拒绝不得留下用途槽");
        Check(index.EntryCount() == 0u, "A6 分配失败不得留下索引项");

        UseIndexReport report;
        Check(index.Query(key, report) != UseIndexVerdict::Unknown,
              "A6 回滚后不得留下永久 unproven");
        Check(!report.coverage_lost, "A6 回滚后覆盖不得被标记为丢失");

        index.SetAllocationFailureForTesting(false);

        ResourceLease retry_lease;
        Check(use.set.AddUse(key, ResourceUsage::Read, retry_lease).Ok(),
              "A6 恢复分配后同一身份必须可以重新登记");
        Check(index.EntryCount() == 1u, "A6 恢复后登记必须成功");
    }

    // ── A7：依赖闭包中的登记失败同样必须整体回滚 ────────────────────────────
    {
        ResourceUseIndex index(1);
        UseSet filler;
        UseSet use;

        Check(filler.Open(&index, 9602u), "A7 填充集合必须打开");
        Check(use.Open(&index, 9603u), "A7 目标集合必须打开");

        ResourceLease filler_lease;
        Check(filler.set.AddUse(MakeKey(22), ResourceUsage::Read, filler_lease).Ok(),
              "A7 填充用途必须登记成功");

        const ResourceIdentity main = MakeKey(23);
        const ResourceIdentity dep  = MakeKey(24);

        ResourceLease lease;
        const FrameDiag diag =
            use.set.AddUseWithDeps(main, ResourceUsage::Read, &dep, 1u, lease);

        Check(!diag.Ok(), "A7 依赖闭包登记失败必须拒绝");
        Check(!lease.IsValid(), "A7 拒绝不得交付租约");
        Check(use.set.GetActiveUseCount() == 0u, "A7 拒绝不得留下主键或依赖槽");
        Check(index.EntryCount() == 1u, "A7 拒绝不得增加索引项");

        UseIndexReport report;
        Check(index.Query(dep, report) != UseIndexVerdict::Unknown,
              "A7 回滚后不得把依赖身份留成永久 unproven");
    }

    // ── R1：并发重绑定必须串行，旧索引排空不得删除新登记 ────────────────────
    //
    // A→B 在「已切到 B、尚未排空 A」时被 B→A 追上：若不串行，B→A 会把条目重新
    // 登记进 A，随后 A→B 的排空又把这条新登记删掉 —— 最终「已切回 A 但 A 里没有
    // 任何登记」，退休侧看到 Unindexed 而静默放行。
    {
        ResourceUseIndex index_a;
        ResourceUseIndex index_b;
        UseSet use;

        Check(use.Open(&index_a, 9701u), "R1 集合必须打开");

        const ResourceIdentity key = MakeKey(31);

        ResourceLease lease;
        Check(use.set.AddUse(key, ResourceUsage::Read, lease).Ok(), "R1 初始用途必须登记");

        struct Park
        {
            hgl::atom_bool inside{false};
            hgl::atom_bool release{false};
        };

        Park park;

        use.set.SetPreDetachBarrierForTesting(
            [](void *user)
            {
                Park *const p = static_cast<Park *>(user);
                p->inside = true;

                for (int i = 0; i < 20000 && !p->release.load(); ++i)
                    hgl::SleepSecond(0.0005);
            }, &park);

        struct Binder : public hgl::Thread
        {
            ResourceUseSet   *set    = nullptr;
            ResourceUseIndex *target = nullptr;

            hgl::atom_bool started{false};
            hgl::atom_bool done{false};

            bool Execute() override
            {
                started = true;
                set->BindUseIndex(target);
                done = true;
                return false;
            }
        };

        Binder to_b;
        to_b.set    = &use.set;
        to_b.target = &index_b;

        Check(to_b.Start(), "R1 A→B 重绑定线程必须启动");

        for (int i = 0; i < 20000 && !park.inside.load(); ++i)
            hgl::SleepSecond(0.0005);

        if (!Check(park.inside.load(), "R1 A→B 必须停在旧索引排空之前"))
        {
            park.release = true;
            WaitThreadOrExit(to_b, "R1 A→B 线程收尾");
            use.set.SetPreDetachBarrierForTesting(nullptr, nullptr);
        }
        else
        {
            Binder to_a;
            to_a.set    = &use.set;
            to_a.target = &index_a;

            Check(to_a.Start(), "R1 B→A 重绑定线程必须启动");

            // 观察窗：第一次排空未完成时，第二次重绑定不得返回。200ms 只是
            // 「未被串行化」的判定上界；被串行的实现会一直阻塞到放行。
            for (int i = 0; i < 400 && !to_a.done.load(); ++i)
                hgl::SleepSecond(0.0005);

            Check(!to_a.done.load(),
                  "R1 旧索引排空未完成时第二次重绑定不得返回（必须串行）");

            park.release = true;

            WaitThreadOrExit(to_b, "R1 A→B 必须结束");
            WaitThreadOrExit(to_a, "R1 B→A 必须结束");

            Check(to_b.done.load() && to_a.done.load(), "R1 两次重绑定都必须完成");
            Check(index_a.EntryCount() == 1u,
                  "R1 最终 A 索引必须保留该集合的登记（旧排空不得删除新登记）");
            Check(index_b.EntryCount() == 0u, "R1 最终 B 索引不得残留登记");

            UseIndexReport report;
            Check(index_a.Query(key, report) != UseIndexVerdict::Unindexed,
                  "R1 最终查询必须仍能看到该用途");

            use.set.SetPreDetachBarrierForTesting(nullptr, nullptr);
        }
    }

    // ── I1：访问租约覆盖「已取指针、未进入查询」的窗口 ──────────────────────
    //
    // 内部在飞计数只覆盖已经进入 Query 的调用者；持有租约但尚未查询的线程
    // 也必须挡住析构。关闭先封新租约，再等租约与在飞查询归零。
    {
        ResourceUseIndex index(8);
        ResourceUseIndexAccess access(&index);

        Check(access.IsValid(), "I1 准入开放时必须交付访问租约");
        Check(index.AccessCount() == 1u, "I1 租约必须计入访问计数");

        const double t0 = GetTimeSec();
        Check(!index.CloseQueryAdmissionAndWait(0.05), "I1 持有租约时关闭必须失败");
        const double elapsed = GetTimeSec() - t0;

        Check(elapsed >= 0.03, "I1 关闭必须真的等待租约（不得立即返回失败）");
        Check(elapsed < 0.5, "I1 关闭必须按单次总预算返回（不得每轮重置超时）");

        access.Reset();
        Check(index.AccessCount() == 0u, "I1 释放租约后访问计数必须归零");
        Check(index.CloseQueryAdmissionAndWait(0.5), "I1 排空后幂等重试必须成功");
    }

    // ── I2：非正超时只做一次非阻塞检查 ─────────────────────────────────────
    {
        ResourceUseIndex index(8);
        ResourceUseIndexAccess access(&index);

        const double t0 = GetTimeSec();
        Check(!index.CloseQueryAdmissionAndWait(0.0), "I2 未排空时零超时必须返回 false");
        Check(GetTimeSec() - t0 < 0.2, "I2 零超时不得退化为阻塞等待");

        access.Reset();
        Check(index.CloseQueryAdmissionAndWait(-1.0), "I2 已排空时负超时必须立即成功");
    }

    // ── I7：有界等待的预算必须取自单调时钟 ──────────────────────────────────
    //
    // 单调时钟的基本契约：非递减。随后用注入的快速时钟证明关闭预算确实按
    // 「时间源采样」计算，而不是固定在墙钟上等待满额时间。
    {
        const uint64 monotonic_begin = GetMonotonicUs();
        hgl::SleepSecond(0.005);
        Check(GetMonotonicUs() >= monotonic_begin, "I7 单调时钟必须非递减");

        ResourceUseIndex index(8);
        ResourceUseIndexAccess access(&index);

        struct FastClock
        {
            hgl::atom_uint64 calls{0};
        };

        FastClock fast_clock;

        // 每次采样前进 1 秒：预算 0.05s 在第二次采样时必然已耗尽。
        // 若实现仍按系统墙钟计算，这里会真实等待 0.05s。
        index.SetBudgetClockForTesting(
            [](void *user) -> PreciseTime
            {
                FastClock *const self = static_cast<FastClock *>(user);
                return static_cast<PreciseTime>(self->calls.fetch_add(1)) + 1.0;
            }, &fast_clock);

        const PreciseTime begin = GetMonotonicSec();
        Check(!index.CloseQueryAdmissionAndWait(0.05), "I7 持有租约时预算耗尽必须失败");
        const PreciseTime elapsed = GetMonotonicSec() - begin;

        Check(elapsed < 0.02, "I7 预算必须按单调时间源推进，不得退化为墙钟等待");
        Check(fast_clock.calls.load() >= 2, "I7 预算必须实际采样单调时间源");

        index.SetBudgetClockForTesting(nullptr, nullptr);
        access.Reset();
        Check(index.CloseQueryAdmissionAndWait(0.5), "I7 释放租约后重试必须成功");
    }

    // ── I8：预算时钟的源码契约（防回退到系统墙钟）───────────────────────────
    {
        AnsiString source;

        if (Check(ReadSourceFile(OS_TEXT("src/Render/Vulkan/ResourceUseIndex.cpp"), source),
                  "I8 ResourceUseIndex.cpp 必须可读"))
        {
            Check(source.Contains("GetMonotonicSec"),
                  "I8 索引关闭预算必须使用单调时钟");
            Check(!source.Contains("GetTimeSec"),
                  "I8 索引关闭预算不得使用系统墙钟");
        }

        source.Clear();

        if (Check(ReadSourceFile(OS_TEXT("inc/hgl/render/vulkan/ResourceUseIndex.h"), source),
                  "I8 ResourceUseIndex.h 必须可读"))
        {
            Check(source.Contains("GetMonotonicSec"),
                  "I8 设备访问门预算必须使用单调时钟（控制块）");
            Check(!source.Contains("GetTimeSec"),
                  "I8 设备访问门预算不得使用系统墙钟");
        }

        source.Clear();

        if (Check(ReadSourceFile(OS_TEXT("src/Render/Vulkan/VKDeviceRuntimeState.cpp"), source),
                  "I8 VKDeviceRuntimeState.cpp 必须可读"))
        {
            Check(!source.Contains("GetTimeSec"),
                  "I8 设备属性不得自行改用系统墙钟");
        }
    }

    // ── I3：关闭后新租约必须为空，新查询保守 Unknown ──────────────────────
    {
        ResourceUseIndex index(8);

        Check(index.CloseQueryAdmissionAndWait(0.1), "I3 空索引关闭必须成功");

        ResourceUseIndexAccess denied(&index);
        Check(!denied.IsValid(), "I3 关闭后新租约必须返回空");

        UseIndexReport report;
        Check(index.Query(MakeKey(31), report) == UseIndexVerdict::Unknown,
              "I3 关闭后新查询必须保守返回 Unknown");
    }

    // ── I4：关闭等待在飞查询，查询退出后重试成功 ────────────────────────────
    {
        ResourceUseIndex index(8);
        UseSet use;

        Check(use.Open(&index, 9801u), "I4 集合必须打开");

        const ResourceIdentity key = MakeKey(32);
        ResourceLease lease;
        Check(use.set.AddUse(key, ResourceUsage::Read, lease).Ok(), "I4 用途必须登记");

        struct QueryPark
        {
            hgl::atom_bool parked{false};
            hgl::atom_bool release{false};
            UseIndexVerdict verdict = UseIndexVerdict::Unknown;

            static void Barrier(void *user) noexcept
            {
                QueryPark *const self = static_cast<QueryPark *>(user);
                self->parked = true;

                while (!self->release.load())
                    hgl::SleepSecond(0.002);
            }
        };

        QueryPark park;

        struct QueryThread : public hgl::Thread
        {
            ResourceUseIndex *index = nullptr;
            ResourceIdentity key;
            QueryPark *park = nullptr;
            UseIndexVerdict verdict = UseIndexVerdict::Unknown;

            bool Execute() override
            {
                UseIndexReport report;
                verdict = index->Query(key, report);
                return false;
            }
        };

        index.SetQueryBarrierForTesting(&QueryPark::Barrier, &park);

        QueryThread query;
        query.index = &index;
        query.key   = key;
        query.park  = &park;

        if (!Check(query.Start(), "I4 查询线程必须启动"))
        {
        }
        else
        {
            const double parked_deadline = GetTimeSec() + 10.0;

            while (!park.parked.load() && GetTimeSec() < parked_deadline)
                hgl::SleepSecond(0.002);

            Check(park.parked.load(), "I4 查询必须停在同步点");

            const double t0 = GetTimeSec();
            Check(!index.CloseQueryAdmissionAndWait(0.05),
                  "I4 有在飞查询时关闭必须失败");
            const double elapsed = GetTimeSec() - t0;

            Check(elapsed >= 0.03, "I4 关闭必须等待在飞查询");
            Check(elapsed < 0.5, "I4 关闭必须按单次总预算返回");

            park.release = true;
            WaitThreadOrExit(query, "I4 查询线程收尾");

            Check(index.CloseQueryAdmissionAndWait(0.5),
                  "I4 在飞查询退出后幂等重试必须成功");
        }

        index.SetQueryBarrierForTesting(nullptr, nullptr);
    }

    // ── R3：生产索引按资源身份动态增长，不保留固定覆盖/闭入快照上限 ─────────
    {
        ResourceUseIndex index;
        UseSet use;

        Check(use.Open(&index, 9951u), "R3 集合必须打开");
        Check(index.GetCapacity() == 0, "R3 生产登记容量必须为动态模式");
        Check(index.GetClosedCapacity() == 0, "R3 生产闭入容量必须为动态模式");

        const uint32 identity_count = 128u;

        for (uint32 i = 0; i < identity_count; ++i)
        {
            const ResourceIdentity key = MakeKey(100u + i);

            Check(index.Register(&use.set, key, i + 1u),
                  "R3 生产动态登记必须接受超过旧固定项数");
            Check(index.DeclareFullCoverage(key),
                  "R3 每个身份都必须能声明动态覆盖");
            Check(index.CloseIdentity(key),
                  "R3 每个身份都必须能动态闭入");
        }

        Check(index.EntryCount() == identity_count,
              "R3 EntryCount 必须汇总全部身份的持有记录");
        Check(index.ClosedCount() == identity_count,
              "R3 ClosedCount 必须汇总全部闭入身份");

        ResourceUseIndex::Stats stats = index.GetStats();
        Check(stats.coverage_entries == identity_count,
              "R3 coverage_entries 必须按身份动态增长");
        Check(stats.closed_identities == identity_count,
              "R3 closed_identities 必须按身份动态增长");

        for (uint32 i = 0; i < identity_count; ++i)
        {
            const ResourceIdentity key = MakeKey(100u + i);
            index.Unregister(&use.set, key);
            index.Forget(key);
        }

        Check(index.EntryCount() == 0u, "R3 注销后不得残留持有记录");
        Check(index.ClosedCount() == 0u, "R3 无持有者后闭入记录必须可回收");
        Check(index.GetStats().coverage_entries == 0u,
              "R3 无持有者后覆盖记录必须可回收");
    }

    // ── R3：源码契约不得恢复固定快照和固定覆盖数组上限 ─────────────────────
    {
        AnsiString source;

        if (Check(ReadSourceFile(OS_TEXT("src/Render/Vulkan/ResourceUseIndex.cpp"), source),
                  "R3 ResourceUseIndex.cpp 必须可读"))
        {
            Check(!source.Contains("kSnapshotLimit"),
                  "R3 查询快照不得恢复固定上限");
            Check(!source.Contains("kCoverageLimit"),
                  "R3 全覆盖表不得恢复固定上限");
            Check(!source.Contains("snapshot_overflow"),
                  "R3 查询快照失败不得沿用固定的溢出语义");
            Check(!source.Contains("overflow_queries"),
                  "R3 查询快照失败统计不得沿用固定的溢出语义");
        }
    }

    // ── I5：解绑后两侧不得残留条目，重绑必须重新登记 ────────────────────────
    {
        ResourceUseIndex index(8);
        UseSet use;

        Check(use.Open(&index, 9901u), "I5 集合必须打开");

        const ResourceIdentity key = MakeKey(33);
        ResourceLease lease;
        Check(use.set.AddUse(key, ResourceUsage::Read, lease).Ok(), "I5 用途必须登记");
        Check(index.EntryCount() == 1u, "I5 绑定后索引必须有一条登记");

        use.set.BindUseIndex(nullptr);
        Check(use.set.GetUseIndex() == nullptr, "I5 解绑后集合不得保留索引指针");
        Check(index.EntryCount() == 0u, "I5 解绑必须摘除旧索引的全部条目");

        UseIndexReport report;
        Check(index.Query(key, report) == UseIndexVerdict::Unindexed,
              "I5 解绑后不得把「查不到」当成已覆盖");

        use.set.BindUseIndex(&index);
        Check(index.EntryCount() == 1u, "I5 重绑必须重新登记当前用途");

        // 同一指针重绑是生产热路径：必须是幂等 no-op，不得误排空自己。
        use.set.BindUseIndex(&index);
        Check(index.EntryCount() == 1u, "I5 同指针重绑必须幂等");
        Check(index.Query(key, report) != UseIndexVerdict::Unindexed,
              "I5 同指针重绑后查询必须仍能看到用途");
    }

    // ── I6：查询在飞时重绑定不得互等，旧索引排空后新登记仍在 ───────────────
    {
        ResourceUseIndex index_a(8);
        ResourceUseIndex index_b(8);
        UseSet use;

        Check(use.Open(&index_a, 9902u), "I6 集合必须打开");

        const ResourceIdentity key = MakeKey(34);
        ResourceLease lease;
        Check(use.set.AddUse(key, ResourceUsage::Read, lease).Ok(), "I6 用途必须登记");

        struct Latch
        {
            hgl::atom_bool parked{false};
            hgl::atom_bool release{false};
            hgl::atom_bool done{false};

            static void QueryBarrier(void *user) noexcept
            {
                Latch *const self = static_cast<Latch *>(user);
                self->parked = true;

                while (!self->release.load())
                    hgl::SleepSecond(0.002);
            }

            static void DetachBarrier(void *user) noexcept
            {
                Latch *const self = static_cast<Latch *>(user);
                self->done = true;

                while (!self->release.load())
                    hgl::SleepSecond(0.002);
            }
        };

        Latch query_latch;
        Latch detach_latch;

        struct QueryThread : public hgl::Thread
        {
            ResourceUseIndex *index = nullptr;
            ResourceIdentity key;

            bool Execute() override
            {
                UseIndexReport report;
                index->Query(key, report);
                return false;
            }
        };

        struct RebindThread : public hgl::Thread
        {
            ResourceUseSet *set = nullptr;
            ResourceUseIndex *target = nullptr;
            hgl::atom_bool finished{false};

            bool Execute() override
            {
                set->BindUseIndex(target);
                finished = true;
                return false;
            }
        };

        index_a.SetQueryBarrierForTesting(&Latch::QueryBarrier, &query_latch);
        use.set.SetPreDetachBarrierForTesting(&Latch::DetachBarrier, &detach_latch);

        QueryThread query;
        query.index = &index_a;
        query.key   = key;

        RebindThread rebind;
        rebind.set    = &use.set;
        rebind.target = &index_b;

        if (!Check(query.Start(), "I6 查询线程必须启动"))
        {
        }
        else
        {
            const double query_deadline = GetTimeSec() + 10.0;

            while (!query_latch.parked.load() && GetTimeSec() < query_deadline)
                hgl::SleepSecond(0.002);

            Check(query_latch.parked.load(), "I6 查询必须停在同步点");

            if (!Check(rebind.Start(), "I6 重绑定线程必须启动"))
            {
            }
            else
            {
                const double detach_deadline = GetTimeSec() + 10.0;

                while (!detach_latch.done.load() && GetTimeSec() < detach_deadline)
                    hgl::SleepSecond(0.002);

                Check(detach_latch.done.load(),
                      "I6 重绑定必须走到旧索引排空之前（不持集合锁）");
                Check(!rebind.finished.load(),
                      "I6 查询在飞时旧索引排空不得提前返回");

                query_latch.release = true;
                WaitThreadOrExit(query, "I6 查询线程收尾");

                detach_latch.release = true;
                WaitThreadOrExit(rebind, "I6 重绑定线程收尾");

                Check(rebind.finished.load(), "I6 重绑定必须完成");
                Check(index_b.EntryCount() == 1u, "I6 新索引必须保留重新登记");
                Check(index_a.EntryCount() == 0u, "I6 旧索引不得残留登记");
            }
        }

        index_a.SetQueryBarrierForTesting(nullptr, nullptr);
        use.set.SetPreDetachBarrierForTesting(nullptr, nullptr);
    }

    // ── R3-F1：查询快照各分配阶段失败必须 fail-closed、归还引用且不留引用表项 ──
    {
        ResourceUseIndex index;
        UseSet first;
        UseSet second;

        Check(first.Open(&index, 9950u), "R3-F1 首个集合必须打开");
        Check(second.Open(&index, 9951u), "R3-F1 第二个集合必须打开");

        const ResourceIdentity key = MakeKey(200u);

        Check(index.Register(&first.set, key, 1u, nullptr, false),
              "R3-F1 首个集合必须登记成功");
        Check(index.Register(&second.set, key, 2u, nullptr, false),
              "R3-F1 第二个集合必须登记成功");
        Check(index.EntryCount() == 2u, "R3-F1 同一身份必须聚合两个持有集合");

        const struct
        {
            uint32 fault;
            uint32 expected_failed;
        } cases[] =
        {
            { ResourceUseIndex::kQuerySnapshotFaultReserve,      2u },
            { ResourceUseIndex::kQuerySnapshotFaultSecondAdd,    1u },
            { ResourceUseIndex::kQuerySnapshotFaultSecondSetRef, 1u },
        };

        uint32 expected_stats = 0;

        for (const auto &item : cases)
        {
            index.SetQuerySnapshotFaultForTesting(item.fault);

            UseIndexReport report;
            Check(index.Query(key, report) == UseIndexVerdict::Unknown,
                  "R3-F1 查询快照分配失败必须保守返回 Unknown");
            Check(report.snapshot_ref_failed == item.expected_failed,
                  "R3-F1 snapshot_ref_failed 必须准确报告未纳入的集合数");
            Check(index.SetRefCount() == 0u,
                  "R3-F1 查询失败必须归还全部快照引用并回收引用表项");

            ++expected_stats;
            Check(index.GetStats().snapshot_ref_failed_queries == expected_stats,
                  "R3-F1 快照失败统计必须按失败查询累计");

            AnsiString description;
            index.DescribeHolders(key, description);
            Check(description.Contains("snapshot-ref-failed"),
                  "R3-F1 诊断输出必须标明快照引用失败");
            Check(index.SetRefCount() == 0u,
                  "R3-F1 诊断快照失败也必须回收引用表项");
        }

        index.SetQuerySnapshotFaultForTesting(ResourceUseIndex::kQuerySnapshotFaultNone);

        UseIndexReport recovered;
        Check(index.Query(key, recovered) != UseIndexVerdict::Unknown,
              "R3-F1 清除注入后同一身份必须恢复正常查询");
        Check(recovered.snapshot_ref_failed == 0u,
              "R3-F1 正常查询不得报告快照引用失败");
        Check(index.SetRefCount() == 0u,
              "R3-F1 正常查询结束后引用表不得残留条目");
    }

    // ── R3-S1：1024/10000 身份动态规模、交错闭入/注销/回收与身份复用 ─────────
    {
        ResourceUseIndex index;
        UseSet primary;
        UseSet secondary;

        Check(primary.Open(&index, 9952u), "R3-S1 主集合必须打开");
        Check(secondary.Open(&index, 9953u), "R3-S1 次集合必须打开");

        constexpr uint32 dynamic_count = 10000u;

        for (uint32 i = 0; i < 1024u; ++i)
            Check(index.Register(&primary.set, MakeKey(1000u + i), i + 1u, nullptr, false),
                  "R3-S1 1024 身份登记必须成功");

        Check(index.EntryCount() == 1024u, "R3-S1 1024 身份必须全部计入");

        for (uint32 i = 1024u; i < dynamic_count; ++i)
            Check(index.Register(&primary.set, MakeKey(1000u + i), i + 1u, nullptr, false),
                  "R3-S1 10000 身份登记必须成功");

        Check(index.EntryCount() == dynamic_count,
              "R3-S1 单集合跨 10000 身份必须动态增长");

        uint32 coverage_count = 0;
        uint32 closed_count   = 0;

        for (uint32 i = 0; i < dynamic_count; ++i)
        {
            const ResourceIdentity key = MakeKey(1000u + i);

            if ((i & 1u) == 0u)
            {
                Check(index.DeclareFullCoverage(key), "R3-S1 动态覆盖声明必须成功");
                ++coverage_count;
            }

            if ((i % 3u) == 0u)
            {
                Check(index.CloseIdentity(key), "R3-S1 动态闭入必须成功");
                ++closed_count;
            }
        }

        Check(index.GetStats().coverage_entries == coverage_count,
              "R3-S1 覆盖计数必须随身份线性增长");
        Check(index.ClosedCount() == closed_count,
              "R3-S1 闭入计数必须随身份线性增长");

        // 同一身份由两个集合共享：注销一方不得抹掉另一方的持有记录。
        UseIndexReport shared_report;

        for (uint32 i = 0; i < 128u; ++i)
        {
            const ResourceIdentity key = MakeKey(1000u + i);
            Check(index.Register(&secondary.set, key, i + 50001u, nullptr, false),
                  "R3-S1 多集合共享身份登记必须成功");
            Check(index.Query(key, shared_report) != UseIndexVerdict::Unknown,
                  "R3-S1 共享身份正常查询必须非 Unknown");
        }

        Check(index.EntryCount() == dynamic_count + 128u,
              "R3-S1 共享身份必须按持有集合分别计数");

        // 有持有者时 Forget 必须拒绝回收；注销后重复 Forget 必须幂等。
        const ResourceIdentity held = MakeKey(1000u);
        index.Forget(held);
        Check(index.IsIdentityClosed(held), "R3-S1 仍有持有者时 Forget 不得清除闭入");
        Check(index.IsFullCoverage(held), "R3-S1 仍有持有者时 Forget 不得清除覆盖");

        index.Unregister(&secondary.set, held);
        Check(index.Query(held, shared_report) != UseIndexVerdict::Unknown,
              "R3-S1 仅注销次集合后主集合仍须守住身份");

        index.Unregister(&primary.set, held);
        index.Forget(held);
        index.Forget(held);
        index.Forget(held);
        Check(!index.IsIdentityClosed(held), "R3-S1 无持有者后 Forget 必须清除闭入");
        Check(!index.IsFullCoverage(held), "R3-S1 无持有者后 Forget 必须清除覆盖");

        // 闭入与注销交错后，再以同身份登记必须重新可见且不继承旧覆盖。
        Check(index.Register(&primary.set, held, 90001u, nullptr, false),
              "R3-S1 回收后同身份必须可重新登记");
        Check(!index.IsFullCoverage(held),
              "R3-S1 Forget 后重新登记不得继承旧覆盖声明");

        index.Unregister(&secondary.set, held);
        index.Forget(held);
        index.Unregister(&primary.set, held);
        index.Forget(held);

        index.UnregisterSet(&primary.set);
        Check(index.EntryCount() == 127u,
              "R3-S1 注销主集合后只应保留次集合剩余的共享记录");

        index.UnregisterSet(&secondary.set);
        Check(index.EntryCount() == 0u,
              "R3-S1 注销全部集合后不得残留持有记录");

        for (uint32 i = 0; i < dynamic_count; ++i)
            index.Forget(MakeKey(1000u + i));

        Check(index.ClosedCount() == 0u, "R3-S1 全部身份回收后闭入计数必须归零");
        Check(index.GetStats().coverage_entries == 0u,
              "R3-S1 全部身份回收后覆盖计数必须归零");

        // 回收后复用第二批身份必须重新动态增长并再次完全回收。
        for (uint32 i = 0; i < 2048u; ++i)
            Check(index.Register(&primary.set, MakeKey(20000u + i), i + 1u, nullptr, false),
                  "R3-S1 回收后第二批身份登记必须成功");

        Check(index.EntryCount() == 2048u,
              "R3-S1 第二批身份必须独立计数");
        index.UnregisterSet(&primary.set);
        Check(index.EntryCount() == 0u,
              "R3-S1 第二批集合注销后必须完全回收");
    }

    // ── R3-A1：稳定运行周期内所有账目必须回到零基线 ─────────────────────────
    {
        ResourceUseIndex index;
        UseSet use;

        Check(use.Open(&index, 9968u), "R3-A1 审计集合必须打开");

        constexpr uint32 cycle_count = 32u;
        constexpr uint32 cycle_identities = 1024u;

        for (uint32 cycle = 0; cycle < cycle_count; ++cycle)
        {
            for (uint32 i = 0; i < cycle_identities; ++i)
            {
                const ResourceIdentity key = MakeKey(5000u + i);

                Check(index.Register(&use.set, key, cycle + i + 1u, nullptr, false),
                      "R3-A1 周期登记必须成功");
                Check(index.DeclareFullCoverage(key),
                      "R3-A1 周期覆盖声明必须成功");
                Check(index.CloseIdentity(key),
                      "R3-A1 周期闭入必须成功");
            }

            for (uint32 i = 0; i < cycle_identities; ++i)
            {
                UseIndexReport report;
                if (index.Query(MakeKey(5000u + i), report) == UseIndexVerdict::Unknown)
                {
                    Check(false, "R3-A1 周期查询不得返回 Unknown");
                    break;
                }
            }

            for (uint32 i = 0; i < cycle_identities; ++i)
                index.Unregister(&use.set, MakeKey(5000u + i));

            for (uint32 i = 0; i < cycle_identities; ++i)
                index.Forget(MakeKey(5000u + i));

            // 漏账记录的分配失败与回收也必须回到零基线。
            const ResourceIdentity failed_key = MakeKey(7777u);

            index.SetAllocationFailureForTesting(true);
            Check(!index.Register(&use.set, failed_key, 1u, nullptr, true),
                  "R3-A1 注入登记分配失败必须拒绝");
            index.SetAllocationFailureForTesting(false);
            Check(index.GetStats().unproven_entries == 1u,
                  "R3-A1 漏账记录必须先真实计入");
            index.Forget(failed_key);
            Check(index.GetStats().unproven_entries == 0u,
                  "R3-A1 无持有者后漏账记录必须可回收");

            const ResourceUseIndex::Stats stats = index.GetStats();

            Check(index.EntryCount() == 0u,
                  "R3-A1 每周期结束 live_entries 必须归零");
            Check(index.ClosedCount() == 0u,
                  "R3-A1 每周期结束 closed 必须归零");
            Check(stats.coverage_entries == 0u,
                  "R3-A1 每周期结束 coverage 必须归零");
            Check(stats.unproven_entries == 0u,
                  "R3-A1 每周期结束 unproven 必须归零");
            Check(index.SetRefCount() == 0u,
                  "R3-A1 每周期结束 set_refs 必须归零");
        }
    }

    // ── R3-C1：并发查询/诊断与注销、闭入、Forget、Detach 交错 ────────────────
    {
        const ResourceIdentity shared_key    = MakeKey(300u);
        const ResourceIdentity ephemeral_key = MakeKey(301u);
        const ResourceIdentity detach_key    = MakeKey(302u);

        ResourceUseIndex index;

        UseSet holders[4];

        for (int i = 0; i < 4; ++i)
            Check(holders[i].Open(&index, 9960u + static_cast<uint64>(i)),
                  "R3-C1 持有集合必须打开");

        Check(index.CloseIdentity(ephemeral_key),
              "R3-C1 瞬时身份前置闭入必须成功");
        Check(index.DeclareFullCoverage(ephemeral_key),
              "R3-C1 瞬时身份前置覆盖声明必须成功");

        for (int i = 0; i < 4; ++i)
            Check(index.Register(&holders[i].set, shared_key,
                                 static_cast<uint32>(1000 + i), nullptr, false),
                  "R3-C1 共享身份前置登记必须成功");

        struct StressState
        {
            ResourceUseIndex *index = nullptr;
            ResourceIdentity shared_key;
            ResourceIdentity ephemeral_key;
            ResourceIdentity detach_key;

            hgl::atom_bool stop{false};
            hgl::atom_int  query_cycles{0};
            hgl::atom_int  mutator_cycles{0};
            hgl::atom_int  ready_queries{0};
            hgl::atom_bool mutator_ready{false};
            hgl::atom_bool unexpected_unknown{false};
        };

        StressState state;
        state.index         = &index;
        state.shared_key    = shared_key;
        state.ephemeral_key = ephemeral_key;
        state.detach_key    = detach_key;

        struct QueryWorker : public hgl::Thread
        {
            StressState *state = nullptr;
            bool announced = false;

            bool Execute() override
            {
                while (!state->stop.load())
                {
                    const ResourceIdentity keys[3] =
                    {
                        state->shared_key,
                        state->ephemeral_key,
                        state->detach_key,
                    };

                    for (int i = 0; i < 3; ++i)
                    {
                        UseIndexReport report;

                        if (state->index->Query(keys[i], report) == UseIndexVerdict::Unknown)
                            state->unexpected_unknown = true;

                        AnsiString description;
                        state->index->DescribeHolders(keys[i], description);
                    }

                    state->query_cycles.fetch_add(1);

                    if (!announced)
                    {
                        state->ready_queries.fetch_add(1);
                        announced = true;
                    }
                }

                return false;
            }
        };

        struct MutatorWorker : public hgl::Thread
        {
            StressState *state = nullptr;
            UseSet *holders = nullptr;

            bool Execute() override
            {
                int cycles = 0;

                while (!state->stop.load())
                {
                    for (int i = 0; i < 4; ++i)
                    {
                        if (((cycles + i) & 1) == 0)
                            state->index->Unregister(&holders[i].set, state->shared_key);
                        else
                            state->index->Register(&holders[i].set, state->shared_key,
                                                   static_cast<uint32>(10000 + cycles + i),
                                                   nullptr, false);
                    }

                    if ((cycles & 7) == 0)
                    {
                        const int target = (cycles >> 3) & 3;

                        state->index->UnregisterSet(&holders[target].set);

                        for (int i = 0; i < 4; ++i)
                            state->index->Register(&holders[i].set, state->shared_key,
                                                   static_cast<uint32>(20000 + cycles + i),
                                                   nullptr, false);
                    }

                    if ((cycles & 3) == 0)
                    {
                        state->index->CloseIdentity(state->ephemeral_key);
                        state->index->DeclareFullCoverage(state->ephemeral_key);
                        state->index->Forget(state->ephemeral_key);
                    }

                    state->mutator_cycles.fetch_add(1);

                    if (!state->mutator_ready.load())
                        state->mutator_ready = true;

                    ++cycles;
                }

                return false;
            }
        };

        struct DetachWorker : public hgl::Thread
        {
            ResourceUseIndex *index = nullptr;
            ResourceUseSet *set = nullptr;
            hgl::atom_bool done{false};

            bool Execute() override
            {
                index->DetachSetAndWait(set);
                done = true;
                return false;
            }
        };

        QueryWorker queries[3];
        MutatorWorker mutator;
        DetachWorker detach_worker;

        for (int i = 0; i < 3; ++i)
            queries[i].state = &state;

        mutator.state   = &state;
        mutator.holders = holders;
        detach_worker.index = &index;

        bool workers_started = true;

        for (int i = 0; i < 3; ++i)
            workers_started = queries[i].Start() && workers_started;

        workers_started = mutator.Start() && workers_started;

        Check(workers_started, "R3-C1 查询与变更线程必须全部启动");

        if (workers_started)
        {
            const double ready_deadline = GetTimeSec() + 10.0;

            while ((state.ready_queries.load() < 3 || !state.mutator_ready.load()) &&
                   GetTimeSec() < ready_deadline)
                hgl::SleepSecond(0.002);

            Check(state.ready_queries.load() >= 3, "R3-C1 三个查询线程必须完成首轮");
            Check(state.mutator_ready.load(), "R3-C1 变更线程必须完成首轮");

            bool detached = false;

            {
                UseSet detach_holder;

                if (Check(detach_holder.Open(&index, 9965u),
                          "R3-C1 待分离集合必须打开") &&
                    Check(index.Register(&detach_holder.set, detach_key, 30001u, nullptr, false),
                          "R3-C1 待分离集合必须登记成功"))
                {
                    detach_worker.set = &detach_holder.set;

                    if (Check(detach_worker.Start(), "R3-C1 分离线程必须启动"))
                    {
                        const double detach_deadline = GetTimeSec() + 10.0;

                        while (!detach_worker.done.load() && GetTimeSec() < detach_deadline)
                            hgl::SleepSecond(0.002);

                        detached = detach_worker.done.load();
                        Check(detached, "R3-C1 查询持续运行时 DetachSetAndWait 必须收敛");

                        WaitThreadOrExit(detach_worker, "R3-C1 分离线程收尾");
                    }
                }

                // 集合析构后查询线程继续运行：若 Detach 没有排空全部快照引用，
                // 后续解引用会访问已销毁集合。线程继续完成至少一轮即可覆盖该窗口。
                if (detached)
                {
                    const int before = state.query_cycles.load();
                    const double progress_deadline = GetTimeSec() + 5.0;

                    while (state.query_cycles.load() <= before &&
                           GetTimeSec() < progress_deadline)
                        hgl::SleepSecond(0.002);

                    Check(state.query_cycles.load() > before,
                          "R3-C1 待分离集合销毁后查询线程必须仍可继续运行");
                }
            }

            state.stop = true;

            for (int i = 0; i < 3; ++i)
                WaitThreadOrExit(queries[i], "R3-C1 查询线程收尾");

            WaitThreadOrExit(mutator, "R3-C1 变更线程收尾");

            Check(state.query_cycles.load() > 0 && state.mutator_cycles.load() > 0,
                  "R3-C1 查询与变更线程必须实际完成并发工作");
            Check(!state.unexpected_unknown.load(),
                  "R3-C1 并发交错期间正常身份不得出现意外 Unknown");
        }

        for (int i = 0; i < 4; ++i)
        {
            index.UnregisterSet(&holders[i].set);
            index.Forget(shared_key);
        }

        index.Forget(ephemeral_key);
        index.Forget(detach_key);

        Check(index.EntryCount() == 0u, "R3-C1 并发收敛后不得残留持有记录");
        Check(index.ClosedCount() == 0u, "R3-C1 并发收敛后闭入计数必须归零");
        Check(index.GetStats().coverage_entries == 0u,
              "R3-C1 并发收敛后覆盖计数必须归零");
        Check(index.SetRefCount() == 0u, "R3-C1 并发收敛后引用表必须为空");
        Check(index.CloseQueryAdmissionAndWait(0.5),
              "R3-C1 查询退出后关闭准入与排空必须成功");
    }

    if (g_failed != 0)
    {
        GLogError(u8"=== TestUseEvidenceCore: %d 项失败 / %d 项检查 ===",                  g_failed, g_passed + g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestUseEvidenceCore: %d 项全部通过 ===", g_passed);
    return 0;
}
